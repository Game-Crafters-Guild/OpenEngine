#pragma once

#include "TerrainSurface/TerrainRuleRowWeights/SurfaceRuleBoxRowSet.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::Components
{
struct TerrainSurfaceRule;
}

namespace GameEngine::Terrain
{
class HeightfieldData;
}

namespace GameEngine::TerrainECS
{

struct ResolvedModifier;
struct SplatTexelLattice;
struct SurfaceRuleHeights;

/// The border-width weight of each rule of a rules set over a rect of splat texels, one texel row at a
/// time: the box mean (SurfaceRuleBoxRowSet) of the rule's condition weight. A row of samples is measured
/// once for all rules. The scratch only grows: keep the object for the next rect of the same thread.
class RuleRowWeights
{
  public:
    /// Starts to measure `rules` over the splat texels [minX, maxX] x [minZ, maxZ] from `heights` on the rect grown by
    /// the box reach and clipped to the window. An `area` multiplies the weights before the box, so its edge is a
    /// border too. `rules`, `area` and the field and lattice of `heights` must stay valid until NextRow returns false.
    void Begin(std::span<const Components::TerrainSurfaceRule> rules, const SurfaceRuleHeights& heights,
               float32 heightScale, int32 minX, int32 minZ, int32 maxX, int32 maxZ, const ResolvedModifier* area);

    /// The samples the rules read: the rect grown by the box reach, clipped to the window.
    uint64 MeasuredSamples() const { return static_cast<uint64>(m_Width) * m_Height; }

    /// Measures until the weights of the next texel row are made, top row first. False when the rect is done.
    bool NextRow();

    /// The splat row of the weights the last NextRow made.
    int32 RowZ() const { return m_RowZ; }

    /// The weight of rule `rule` at each texel of that row from minX, or an empty span when no weight of
    /// the row is above 0.
    std::span<const float32> Row(uint32 rule) const { return m_Boxes.Row(rule); }

  private:
    // Measures the next row of samples into every rule's box.
    void MeasureRow();

    std::span<const Components::TerrainSurfaceRule> m_Rules;
    const Terrain::HeightfieldData* m_Field = nullptr; // the Field and Lattice of the heights that Begin took
    const SplatTexelLattice* m_Lattice = nullptr;
    const ResolvedModifier* m_Area = nullptr;
    bool m_AreaInBand = true; // the measured rect is inside the near band: the area evaluates at the frame values
    float32 m_HeightScale = 0.0f;
    int32 m_FirstX = 0; // the measured rect in window samples
    int32 m_FirstZ = 0;
    uint32 m_Width = 0;
    uint32 m_Height = 0;
    uint32 m_Measured = 0; // the rows of samples measured
    int32 m_MinZ = 0;      // the splat row of the measured rect's first row
    int32 m_RowZ = 0;
    SurfaceRuleBoxRowSet m_Boxes;
    std::vector<float32> m_AreaWeights;      // the area's shape weight at each sample of the row
    std::vector<float32> m_SlopeNormalized;  // the measurements of the row (TerrainRuleSampleRow)
    std::vector<float32> m_SlopeDegrees;
    std::vector<float32> m_HeightMeters;
    std::vector<float32> m_LatitudeDegrees;  // 0: a planar sample has no latitude
};

} // namespace GameEngine::TerrainECS
