#include "Terrain/CDLODQuadtree.h"
#include "Terrain/Heightfield.h"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace GameEngine::Terrain
{
namespace
{

// An inclusive run of finest nodes along one axis.
struct NodeRun
{
    uint32 First = 0;
    uint32 Last = 0;
};

uint32 SamplesPerNode(uint32 fieldSamples, uint32 nodes)
{
    return std::max(1u, (fieldSamples - 1u) / nodes);
}

// The samples of one finest node along one axis.
struct SampleRun
{
    int32 Start = 0;
    int32 Size = 0; // past the field for the last nodes: GetMinMax ends at its edge
};

SampleRun SamplesOf(uint32 node, uint32 fieldSamples, uint32 nodes)
{
    const uint32 samplesPerNode = SamplesPerNode(fieldSamples, nodes);
    return {static_cast<int32>(std::min(node * samplesPerNode, fieldSamples - 1u)),
            static_cast<int32>(node + 1u == nodes ? fieldSamples : samplesPerNode + 1u)};
}

// The nodes that read a sample of [minSample, maxSample]. Neighbors share their edge samples, so the run is one node
// wider on each side.
NodeRun NodesOver(int32 minSample, int32 maxSample, uint32 fieldSamples, uint32 nodes)
{
    const auto samplesPerNode = static_cast<int32>(SamplesPerNode(fieldSamples, nodes));
    const int32 last = static_cast<int32>(nodes) - 1;
    const int32 low = std::max(0, minSample);
    const int32 high = std::max(low, maxSample);
    // Every node past the field reads its last sample.
    const bool readsLastSample = high >= static_cast<int32>(fieldSamples) - 1;
    return {static_cast<uint32>(std::clamp(low / samplesPerNode - 1, 0, last)),
            static_cast<uint32>(readsLastSample ? last : std::min(high / samplesPerNode + 1, last))};
}

} // namespace

uint32 CDLODQuadtree::GetNodesPerAxisAtLevel(uint32 level) const
{
    if (level >= m_NumLevels)
        return 0;
    return m_LevelSizes[level];
}

const CDLODQuadtree::Node& CDLODQuadtree::GetNode(uint32 level, uint32 x, uint32 z) const
{
    return m_Nodes[GetNodeIndex(level, x, z)];
}

uint32 CDLODQuadtree::GetNodeIndex(uint32 level, uint32 x, uint32 z) const
{
    assert(level < m_NumLevels);
    assert(x < m_LevelSizes[level] && z < m_LevelSizes[level]);
    return m_LevelOffsets[level] + z * m_LevelSizes[level] + x;
}

void CDLODQuadtree::AllocateLevels(uint32 numLevels)
{
    assert(numLevels > 0 && numLevels <= kMaxLODLevels);

    m_NumLevels = numLevels;
    m_LevelOffsets.resize(numLevels);
    m_LevelSizes.resize(numLevels);

    uint32 totalNodes = 0;
    for (uint32 level = 0; level < numLevels; ++level)
    {
        const uint32 nodesPerAxis = 1u << (numLevels - 1 - level);
        m_LevelSizes[level] = nodesPerAxis;
        m_LevelOffsets[level] = totalNodes;
        totalNodes += nodesPerAxis * nodesPerAxis;
    }

    m_Nodes.assign(totalNodes, Node{0.0f, 0.0f});
}

void CDLODQuadtree::ReadFinestNode(const HeightfieldData& heightfield, uint32 x, uint32 z)
{
    const SampleRun runX = SamplesOf(x, heightfield.GetWidth(), m_LevelSizes[0]);
    const SampleRun runZ = SamplesOf(z, heightfield.GetHeight(), m_LevelSizes[0]);
    Node& node = m_Nodes[GetNodeIndex(0, x, z)];
    heightfield.GetMinMax(runX.Start, runZ.Start, runX.Size, runZ.Size, node.MinHeight, node.MaxHeight);
}

void CDLODQuadtree::BuildCoarseLevelsFromChildren()
{
    for (uint32 level = 1; level < m_NumLevels; ++level)
    {
        const uint32 nodesPerAxis = m_LevelSizes[level];
        const uint32 childLevel = level - 1;

        for (uint32 z = 0; z < nodesPerAxis; ++z)
        {
            for (uint32 x = 0; x < nodesPerAxis; ++x)
            {
                float32 minH = std::numeric_limits<float32>::max();
                float32 maxH = std::numeric_limits<float32>::lowest();

                for (uint32 cz = 0; cz < 2; ++cz)
                {
                    for (uint32 cx = 0; cx < 2; ++cx)
                    {
                        const uint32 childX = x * 2 + cx;
                        const uint32 childZ = z * 2 + cz;

                        if (childX < m_LevelSizes[childLevel] && childZ < m_LevelSizes[childLevel])
                        {
                            const Node& child = GetNode(childLevel, childX, childZ);
                            minH = std::min(minH, child.MinHeight);
                            maxH = std::max(maxH, child.MaxHeight);
                        }
                    }
                }

                const uint32 idx = m_LevelOffsets[level] + z * nodesPerAxis + x;
                m_Nodes[idx].MinHeight = minH;
                m_Nodes[idx].MaxHeight = maxH;
            }
        }
    }
}

void CDLODQuadtree::PatchRegion(const HeightfieldData& heightfield,
                                int32 minSampleX, int32 minSampleZ,
                                int32 maxSampleX, int32 maxSampleZ)
{
    if (m_Nodes.empty() || m_NumLevels == 0)
        return; // not built; the caller must Build() first

    const NodeRun nodesX = NodesOver(minSampleX, maxSampleX, heightfield.GetWidth(), m_LevelSizes[0]);
    const NodeRun nodesZ = NodesOver(minSampleZ, maxSampleZ, heightfield.GetHeight(), m_LevelSizes[0]);
    for (uint32 z = nodesZ.First; z <= nodesZ.Last; ++z)
    {
        for (uint32 x = nodesX.First; x <= nodesX.Last; ++x)
            ReadFinestNode(heightfield, x, z);
    }
    BuildCoarseLevelsFromChildren();
}

bool CDLODQuadtree::TryGetGlobalHeightRange(float32& outMin, float32& outMax) const
{
    if (m_Nodes.empty())
        return false;
    // The last level is the root alone.
    const Node& root = m_Nodes[m_LevelOffsets[m_NumLevels - 1]];
    outMin = root.MinHeight;
    outMax = root.MaxHeight;
    return true;
}

void CDLODQuadtree::Build(const HeightfieldData& heightfield, uint32 numLevels)
{
    AllocateLevels(numLevels);
    for (uint32 z = 0; z < m_LevelSizes[0]; ++z)
    {
        for (uint32 x = 0; x < m_LevelSizes[0]; ++x)
            ReadFinestNode(heightfield, x, z);
    }
    BuildCoarseLevelsFromChildren();
}

} // namespace GameEngine::Terrain
