#pragma once

#include "Terrain/TerrainTypes.h"

#include <cstddef>
#include <vector>

namespace GameEngine::Terrain
{

class HeightfieldData;

// Quadtree built over a heightfield for CDLOD LOD selection.
// Each node stores the min/max height of its covered region,
// enabling fast frustum culling with tight vertical bounds.
//
// The tree is a complete quadtree stored as a flat array (level-order).
// Level 0 = finest subdivision (2^(numLevels-1) nodes per axis).
// Level numLevels-1 = root (one node covering the entire terrain).
class CDLODQuadtree
{
public:
    CDLODQuadtree() = default;

    // Build the quadtree from a heightfield.
    // `numLevels` determines the depth (finest level has 2^(numLevels-1) nodes per axis).
    void Build(const HeightfieldData& heightfield, uint32 numLevels);

    // Re-scan only the finest-level nodes overlapping the sample rect
    // [minSampleX, maxSampleX] x [minSampleZ, maxSampleZ] (inclusive) from the
    // current heightfield, then re-derive every coarser level. The tree must
    // already be Build()-t. Nodes whose samples didn't change keep their
    // values, so the result is bit-identical to a full Build() whenever the
    // only samples that moved lie within the rect — the region-bake analogue of
    // Build(), avoiding an O(all-samples) rebuild per modifier edit.
    void PatchRegion(const HeightfieldData& heightfield,
                     int32 minSampleX, int32 minSampleZ,
                     int32 maxSampleX, int32 maxSampleZ);

    // The range of every sample of the field at the last Build or PatchRegion (O(1)). False when the tree is not built.
    bool TryGetGlobalHeightRange(float32& outMin, float32& outMax) const;

    // ---- Queries ----

    uint32 GetNumLevels() const { return m_NumLevels; }
    uint32 GetNodesPerAxisAtLevel(uint32 level) const;
    uint32 GetTotalNodeCount() const { return static_cast<uint32>(m_Nodes.size()); }

    struct Node
    {
        float32 MinHeight;
        float32 MaxHeight;
    };

    // Get a node by level and grid position within that level.
    const Node& GetNode(uint32 level, uint32 x, uint32 z) const;

    // Get the flat array index for a node.
    uint32 GetNodeIndex(uint32 level, uint32 x, uint32 z) const;

    bool IsBuilt() const { return !m_Nodes.empty(); }

private:
    // Allocate the node structure for `numLevels`, every node at min=0, max=0.
    void AllocateLevels(uint32 numLevels);

    // Reads the samples of a finest node, shared edges included. The last node of an axis reads to the end of the
    // field, and a node past the field reads the last sample, so the finest nodes hold every sample.
    void ReadFinestNode(const HeightfieldData& heightfield, uint32 x, uint32 z);

    // Build every level above the finest one by merging 2x2 children:
    //   parent.MinHeight = min(children), parent.MaxHeight = max(children).
    void BuildCoarseLevelsFromChildren();

    uint32 m_NumLevels = 0;
    std::vector<uint32> m_LevelOffsets; // start index in m_Nodes for each level
    std::vector<uint32> m_LevelSizes;   // nodes-per-axis at each level
    std::vector<Node> m_Nodes;
};

} // namespace GameEngine::Terrain
