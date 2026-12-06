#include "TerrainSurface/TerrainRuleRowWeights/TerrainRuleRowWeights.h"

#include "Components/Terrain/TerrainSurfaceRules.h"
#include "ModifierStack/TerrainModifierFootprint.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainRuleNoise.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"
#include "TerrainSurface/TerrainSurfaceRuleRow.h"

#include <algorithm>
#include <cassert>
#include <cstddef>

namespace GameEngine::TerrainECS
{

void RuleRowWeights::Begin(std::span<const Components::TerrainSurfaceRule> rules, const SurfaceRuleHeights& heights,
                           float32 heightScale, int32 minX, int32 minZ, int32 maxX, int32 maxZ,
                           const ResolvedModifier* area)
{
    assert(!rules.empty() && minX <= maxX && minZ <= maxZ);
    const Terrain::HeightfieldData& field = *heights.Field;
    const SplatTexelLattice& lattice = *heights.Lattice;
    const int32 lastX = static_cast<int32>(field.GetWidth()) - 1;
    const int32 lastZ = static_cast<int32>(field.GetHeight()) - 1;
    assert(minX + heights.SplatX >= 0 && minZ + heights.SplatZ >= 0 && maxX + heights.SplatX <= lastX &&
           maxZ + heights.SplatZ <= lastZ);
    const int64 radiusX = SurfaceRuleBorderRadius(lattice.SpacingX);
    const int64 radiusZ = SurfaceRuleBorderRadius(lattice.SpacingZ);
    // The measured rect in window samples.
    m_FirstX = static_cast<int32>(std::max<int64>(0, int64{minX} + heights.SplatX - radiusX));
    m_FirstZ = static_cast<int32>(std::max<int64>(0, int64{minZ} + heights.SplatZ - radiusZ));
    const int32 endX = static_cast<int32>(std::min<int64>(lastX, int64{maxX} + heights.SplatX + radiusX));
    const int32 endZ = static_cast<int32>(std::min<int64>(lastZ, int64{maxZ} + heights.SplatZ + radiusZ));
    m_Width = static_cast<uint32>(endX - m_FirstX + 1);
    m_Height = static_cast<uint32>(endZ - m_FirstZ + 1);
    m_AreaInBand = BoxInNearBand(lattice.WorldX[static_cast<std::size_t>(m_FirstX)],
                                 lattice.WorldZ[static_cast<std::size_t>(m_FirstZ)],
                                 lattice.WorldX[static_cast<std::size_t>(endX)], lattice.WorldZ[static_cast<std::size_t>(endZ)]);
    m_MinZ = m_FirstZ - heights.SplatZ;
    m_Rules = rules;
    m_Field = heights.Field;
    m_Lattice = heights.Lattice;
    m_Area = area;
    m_HeightScale = heightScale;
    m_Measured = 0;

    // The texel rect inside the measured rect.
    const uint32 outFirstX = static_cast<uint32>(minX + heights.SplatX - m_FirstX);
    const uint32 outFirstZ = static_cast<uint32>(minZ + heights.SplatZ - m_FirstZ);
    m_Boxes.Begin(rules.size(), m_Width, m_Height, static_cast<uint32>(radiusX), static_cast<uint32>(radiusZ),
                  outFirstX, outFirstX + static_cast<uint32>(maxX - minX), outFirstZ,
                  outFirstZ + static_cast<uint32>(maxZ - minZ));
    // The scratch only grows: a row writes every value it reads.
    if (m_AreaWeights.size() < m_Width)
    {
        m_AreaWeights.resize(m_Width);
        m_SlopeNormalized.resize(m_Width);
        m_SlopeDegrees.resize(m_Width);
        m_HeightMeters.resize(m_Width);
        m_LatitudeDegrees.resize(m_Width, 0.0f);
    }
}

bool RuleRowWeights::NextRow()
{
    while (!m_Boxes.RowReady())
    {
        if (m_Boxes.Done())
            return false;
        MeasureRow();
    }
    m_RowZ = m_MinZ + static_cast<int32>(m_Boxes.ReadyRow());
    m_Boxes.TakeRow();
    return true;
}

void RuleRowWeights::MeasureRow()
{
    const Terrain::HeightfieldData& field = *m_Field;
    const SplatTexelLattice& lattice = *m_Lattice;
    const int32 sz = m_FirstZ + static_cast<int32>(m_Measured);
    const float32 worldZ = lattice.WorldZ[static_cast<std::size_t>(sz)];
    const std::span<const float32> worldX =
        std::span<const float32>(lattice.WorldX).subspan(static_cast<std::size_t>(m_FirstX), m_Width);
    // The lattice is in the area's bake frame; the rule noise reads the frame's anchor plus the frame position.
    const float32 noiseAnchorX = m_Area ? m_Area->FrameAnchorX : 0.0f;
    const float32 noiseAnchorZ = m_Area ? m_Area->FrameAnchorZ : 0.0f;
    for (uint32 x = 0; x < m_Width; ++x)
    {
        const int32 sx = m_FirstX + static_cast<int32>(x);
        // Outside the area every condition weight is 0, so the sample is not measured. Past the near band the area
        // evaluates in its own frame (SampleFrameOf).
        m_AreaWeights[x] = 1.0f;
        if (m_Area && m_AreaInBand)
            m_AreaWeights[x] = ComputeWeight(*m_Area, worldX[x], worldZ);
        else if (m_Area)
        {
            float32 areaX = 0.0f;
            float32 areaZ = 0.0f;
            const ResolvedModifier& area = SampleFrameOf(*m_Area, worldX[x], worldZ, lattice.ExactX[static_cast<std::size_t>(sx)],
                                                         lattice.ExactZ[static_cast<std::size_t>(sz)], areaX, areaZ);
            m_AreaWeights[x] = ComputeWeight(area, areaX, areaZ);
        }
        if (!(m_AreaWeights[x] > 0.0f))
        {
            m_SlopeNormalized[x] = 0.0f;
            m_SlopeDegrees[x] = 0.0f;
            m_HeightMeters[x] = 0.0f;
            continue;
        }
        const auto normal = field.ComputeNormal(sx, sz, lattice.SpacingX, lattice.SpacingZ);
        const TerrainRuleSample sample =
            MakeTerrainRuleSample(normal.x, normal.y, normal.z,
                                  field.GetSample(static_cast<uint32>(sx), static_cast<uint32>(sz)), m_HeightScale,
                                  worldX[x], worldZ);
        m_SlopeNormalized[x] = sample.SlopeNormalized;
        m_SlopeDegrees[x] = sample.SlopeDegrees;
        m_HeightMeters[x] = sample.HeightMeters;
    }
    // A planar sample has no latitude: MakeTerrainRuleSample leaves it 0.
    const TerrainRuleSampleRow samples{std::span<const float32>(m_SlopeNormalized).first(m_Width),
                                       std::span<const float32>(m_SlopeDegrees).first(m_Width),
                                       std::span<const float32>(m_HeightMeters).first(m_Width),
                                       std::span<const float32>(m_LatitudeDegrees).first(m_Width)};
    for (std::size_t r = 0; r < m_Rules.size(); ++r)
    {
        const std::span<float32> weights = m_Boxes.WeightsToAdd(r);
        EvaluatePlanarSurfaceRuleWeightRow(m_Rules[r], samples, worldX, worldZ, noiseAnchorX, noiseAnchorZ, weights);
        for (uint32 x = 0; x < m_Width; ++x)
            weights[x] = m_AreaWeights[x] > 0.0f ? weights[x] * m_AreaWeights[x] : 0.0f;
    }
    m_Boxes.AddRow();
    ++m_Measured;
}

} // namespace GameEngine::TerrainECS
