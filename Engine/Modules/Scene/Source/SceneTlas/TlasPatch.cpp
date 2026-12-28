// In-place edits of one sector's tree: the refit routes the few records whose sector set changes
// through them, so a mover that crosses a sector line costs a walk of the tree's depth, not a
// rebuild of the sector or a reconcile of every record.

#include "TlasInternal.h"

#include <algorithm>
#include <cassert>

namespace GameEngine::Scene::Internal
{

namespace
{

constexpr uint32 kNoParent = ~0u;

// A sector is rebuilt when its in-place edits since its last build pass a quarter of its leaves (at
// least kMinPatchEditsBeforeRebuild): each insert is best only for its own leaf, so the tree drifts. A
// bound in proportion to n leaves spreads the O(n log n) rebuild to O(log n) per edit.
constexpr uint32 kPatchEditsPerLeafDivisor = 4u;
constexpr uint32 kMinPatchEditsBeforeRebuild = 16u;

// Counts one edit and returns true when the sector passed its edit bound.
bool CountEditAndCheckBound(SectorState& sector)
{
    ++sector.PatchEditsSinceBuild;
    const uint32 liveLeaves = static_cast<uint32>(sector.EntityToLeaf.size());
    return sector.PatchEditsSinceBuild > std::max(kMinPatchEditsBeforeRebuild, liveLeaves / kPatchEditsPerLeafDivisor);
}

AABB Union(const AABB& a, const AABB& b)
{
    AABB out = a;
    out.Expand(b);
    return out;
}

uint32 AllocateNode(SectorState& sector)
{
    sector.Nodes.emplace_back();
    return static_cast<uint32>(sector.Nodes.size() - 1u);
}

// Copies node `from` into slot `to` and points its children, or its leaves, at `to`. The parent's
// child index and the moved node's Parent stay the caller's to set.
void MoveNode(SectorState& sector, uint32 from, uint32 to)
{
    sector.Nodes[to] = sector.Nodes[from];
    const TlasNode& moved = sector.Nodes[to];
    if (moved.LeafCount > 0u)
    {
        for (uint32 i = 0; i < moved.LeafCount; ++i)
            sector.Leaves[moved.FirstLeaf + i].ParentNode = to;
        return;
    }
    sector.Nodes[moved.Left].Parent = to;
    sector.Nodes[moved.Right].Parent = to;
}

// Recomputes the box of `node` and of each ancestor up to the root, and the sector's inner area.
void RefitNodeAndAncestors(SectorState& sector, uint32 node)
{
    for (uint32 cursor = node; cursor != kNoParent; cursor = sector.Nodes[cursor].Parent)
    {
        TlasNode& current = sector.Nodes[cursor];
        if (current.LeafCount > 0u)
        {
            current.Bounds = LeafNodeBounds(sector, current);
            continue;
        }
        const AABB bounds = Union(sector.Nodes[current.Left].Bounds, sector.Nodes[current.Right].Bounds);
        sector.InnerArea += static_cast<float64>(bounds.SurfaceArea()) - current.Bounds.SurfaceArea();
        current.Bounds = bounds;
    }
}

// The surface area that a pair of `child` and `box` adds below a node: all of it for a leaf node,
// which gets a new parent, else only the growth of `child`.
float32 ChildPairCost(const TlasNode& child, const AABB& box)
{
    const float32 combined = Union(child.Bounds, box).SurfaceArea();
    return child.LeafCount > 0u ? combined : combined - child.Bounds.SurfaceArea();
}

// The node that `box` gets as its sibling, by the least surface-area growth on the way down from the
// root, and that node's depth (the root is depth 1).
std::pair<uint32, uint32> ChooseSibling(const SectorState& sector, const AABB& box)
{
    uint32 node = 0u;
    uint32 depth = 1u;
    while (sector.Nodes[node].LeafCount == 0u)
    {
        const TlasNode& current = sector.Nodes[node];
        const float32 combined = Union(current.Bounds, box).SurfaceArea();
        const float32 pairHere = 2.0f * combined;
        const float32 inherited = 2.0f * (combined - current.Bounds.SurfaceArea());
        const float32 costLeft = ChildPairCost(sector.Nodes[current.Left], box) + inherited;
        const float32 costRight = ChildPairCost(sector.Nodes[current.Right], box) + inherited;
        if (pairHere < costLeft && pairHere < costRight)
            break;
        node = costLeft <= costRight ? current.Left : current.Right;
        ++depth;
    }
    return {node, depth};
}

}  // anon namespace

bool PatchInsertLeaf(SectorState& sector, const TlasLeaf& leaf)
{
    const uint32 slot = static_cast<uint32>(sector.Leaves.size());
    sector.Leaves.push_back(leaf);
    sector.EntityToLeaf[leaf.Entity] = slot;

    if (sector.Nodes.empty())
    {
        TlasNode root{};
        root.Bounds = leaf.Bounds;
        root.Parent = kNoParent;
        root.FirstLeaf = slot;
        root.LeafCount = 1u;
        sector.Nodes.push_back(root);
        sector.Leaves[slot].ParentNode = 0u;
        return CountEditAndCheckBound(sector);
    }

    // The sibling moves to a new slot, and its old slot becomes the pair's parent, so the node above
    // keeps its child index (the root stays at index 0).
    const auto [sibling, depth] = ChooseSibling(sector, leaf.Bounds);
    const uint32 movedSibling = AllocateNode(sector);
    const uint32 leafNode = AllocateNode(sector);
    MoveNode(sector, sibling, movedSibling);
    sector.Nodes[movedSibling].Parent = sibling;

    TlasNode& newLeafNode = sector.Nodes[leafNode];
    newLeafNode = TlasNode{};
    newLeafNode.Bounds = leaf.Bounds;
    newLeafNode.Parent = sibling;
    newLeafNode.FirstLeaf = slot;
    newLeafNode.LeafCount = 1u;
    sector.Leaves[slot].ParentNode = leafNode;

    TlasNode& pair = sector.Nodes[sibling];
    pair.Left = movedSibling;
    pair.Right = leafNode;
    pair.FirstLeaf = 0u;
    pair.LeafCount = 0u;
    // The pair is a new inner node with the sibling's box until its refit; the moved sibling keeps its
    // own share of the inner area.
    sector.InnerArea += pair.Bounds.SurfaceArea();
    RefitNodeAndAncestors(sector, sibling);
    const bool overBound = CountEditAndCheckBound(sector);
    return overBound || depth + 1u > kMaxPatchedDepth;
}

bool PatchRemoveLeaf(SectorState& sector, GameEngine::ECS::EntityHandle entity)
{
    const auto leafIt = sector.EntityToLeaf.find(entity);
    if (leafIt == sector.EntityToLeaf.end())
        return false;
    const uint32 slot = leafIt->second;
    sector.EntityToLeaf.erase(leafIt);
    if (sector.EntityToLeaf.empty())
    {
        sector.Nodes.clear();
        sector.Leaves.clear();
        sector.DeadNodes = 0u;
        sector.PatchEditsSinceBuild = 0u;
        sector.InnerArea = 0.0;
        sector.InnerAreaAtBuild = 0.0;
        return false;
    }

    // The last leaf of the node's range takes the removed one's slot, and the range shrinks by one.
    const uint32 nodeIndex = sector.Leaves[slot].ParentNode;
    TlasNode& node = sector.Nodes[nodeIndex];
    const uint32 last = node.FirstLeaf + node.LeafCount - 1u;
    if (slot != last)
    {
        sector.Leaves[slot] = sector.Leaves[last];
        sector.EntityToLeaf[sector.Leaves[slot].Entity] = slot;
    }
    TlasLeaf& dead = sector.Leaves[last];
    dead = TlasLeaf{};
    dead.Bounds = AABB::Empty();
    dead.LayerMask = Rendering::RenderLayerMask::None();
    dead.InstanceMask = 0u;
    --node.LeafCount;
    if (node.LeafCount > 0u)
    {
        RefitNodeAndAncestors(sector, nodeIndex);
        return CountEditAndCheckBound(sector);
    }

    // An empty leaf node goes, and its sibling takes their parent's slot. The sector holds another
    // entity, so the empty node is not the root.
    const uint32 parent = node.Parent;
    assert(parent != kNoParent);
    const uint32 sibling = sector.Nodes[parent].Left == nodeIndex ? sector.Nodes[parent].Right
                                                                   : sector.Nodes[parent].Left;
    const uint32 grandParent = sector.Nodes[parent].Parent;
    sector.InnerArea -= sector.Nodes[parent].Bounds.SurfaceArea();
    MoveNode(sector, sibling, parent);
    sector.Nodes[parent].Parent = grandParent;
    sector.Nodes[nodeIndex] = TlasNode{};
    sector.Nodes[sibling] = TlasNode{};
    sector.DeadNodes += 2u;
    if (grandParent != kNoParent)
        RefitNodeAndAncestors(sector, grandParent);
    return CountEditAndCheckBound(sector);
}

void PatchRefitLeaf(SectorState& sector, uint32 leafIndex)
{
    RefitNodeAndAncestors(sector, sector.Leaves[leafIndex].ParentNode);
}

}  // namespace GameEngine::Scene::Internal
