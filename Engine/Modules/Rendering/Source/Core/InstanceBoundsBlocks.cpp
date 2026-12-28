#include "Rendering/Core/InstanceBoundsBlocks.h"

#include "Types/GeometricReserve.h"

#include <algorithm>
#include <cassert>

namespace GameEngine::Rendering
{

namespace
{
constexpr uint8_t kNoted = 1u;
constexpr uint8_t kStale = 2u;

// One bit for each face of a box.
constexpr uint32_t kMinX = 1u << 0u;
constexpr uint32_t kMinY = 1u << 1u;
constexpr uint32_t kMinZ = 1u << 2u;
constexpr uint32_t kMaxX = 1u << 3u;
constexpr uint32_t kMaxY = 1u << 4u;
constexpr uint32_t kMaxZ = 1u << 5u;

uint32_t BlockCountFor(size_t rows)
{
    return static_cast<uint32_t>((rows + InstanceBoundsBlocks::kBlockRows - 1u) / InstanceBoundsBlocks::kBlockRows);
}

// The faces of `bounds` that `oldBox` reaches and `newBox` does not: without the row, those faces can
// shrink. A NaN in `newBox` does not reach a face, so a NaN sphere keeps no face.
uint8_t FacesLeft(const Mathematics::AABB& oldBox, const Mathematics::AABB& newBox, const Mathematics::AABB& bounds)
{
    const uint32_t faces = (oldBox.min.x <= bounds.min.x && !(newBox.min.x <= bounds.min.x) ? kMinX : 0u) |
                           (oldBox.min.y <= bounds.min.y && !(newBox.min.y <= bounds.min.y) ? kMinY : 0u) |
                           (oldBox.min.z <= bounds.min.z && !(newBox.min.z <= bounds.min.z) ? kMinZ : 0u) |
                           (oldBox.max.x >= bounds.max.x && !(newBox.max.x >= bounds.max.x) ? kMaxX : 0u) |
                           (oldBox.max.y >= bounds.max.y && !(newBox.max.y >= bounds.max.y) ? kMaxY : 0u) |
                           (oldBox.max.z >= bounds.max.z && !(newBox.max.z >= bounds.max.z) ? kMaxZ : 0u);
    return static_cast<uint8_t>(faces);
}

constexpr uint32_t kFaceCount = 6u;

// How far `box` reaches out on face `face` (the bit index above): larger is farther out. An empty box
// reaches no farther than any other box.
float Reach(const Mathematics::AABB& box, uint32_t face)
{
    return face < 3u ? -box.min[face] : box.max[face - 3u];
}
} // namespace

void InstanceBoundsBlocks::BlockChange::Combine(const BlockChange& other)
{
    assert(other.Block == Block && "InstanceBoundsBlocks: combine changes of one block only");
    Added.Expand(other.Added);
    LeftBlockFace = LeftBlockFace || other.LeftBlockFace;
    LeftWholeFaces = static_cast<uint8_t>(LeftWholeFaces | other.LeftWholeFaces);
}

void InstanceBoundsBlocks::Reserve(size_t rowCapacity)
{
    const uint32_t blocks = BlockCountFor(rowCapacity);
    if (blocks <= m_BlockBoxes.size())
        return;
    m_BlockBoxes.resize(blocks, Mathematics::AABB::Empty());
    m_BlockAdded.resize(blocks, Mathematics::AABB::Empty());
    m_BlockState.resize(blocks, 0u);
    ReserveGeometric(m_NotedBlocks, blocks);
    ReserveGeometric(m_StaleBlocks, blocks);
}

void InstanceBoundsBlocks::Clear()
{
    std::fill(m_BlockBoxes.begin(), m_BlockBoxes.end(), Mathematics::AABB::Empty());
    std::fill(m_BlockAdded.begin(), m_BlockAdded.end(), Mathematics::AABB::Empty());
    std::fill(m_BlockState.begin(), m_BlockState.end(), uint8_t{0u});
    m_NotedBlocks.clear();
    m_LeftFaces = 0u;
    m_RowCount = 0u;
    m_TableBlocks = 0u;
    m_Box = Mathematics::AABB::Empty();
}

bool InstanceBoundsBlocks::Classify(uint32_t row, const Mathematics::AABB& oldBox, const Mathematics::AABB& newBox,
                                    BlockChange& change) const
{
    change.Block = row / kBlockRows;
    assert(change.Block < m_BlockBoxes.size() && "InstanceBoundsBlocks: Reserve the row capacity first");
    change.Added = newBox;
    // A row that moves outward, slides along a face or grows keeps every face that it reached.
    const bool hadBox = !oldBox.IsEmpty();
    change.LeftBlockFace = hadBox && FacesLeft(oldBox, newBox, m_BlockBoxes[change.Block]) != 0u;
    change.LeftWholeFaces = hadBox ? FacesLeft(oldBox, newBox, m_Box) : uint8_t{0u};
    return change.LeftBlockFace || !newBox.IsEmpty();
}

void InstanceBoundsBlocks::Merge(const BlockChange& change)
{
    uint8_t& state = m_BlockState[change.Block];
    if ((state & kNoted) == 0u)
        m_NotedBlocks.push_back(change.Block);
    state = static_cast<uint8_t>(state | kNoted | (change.LeftBlockFace ? kStale : 0u));
    m_BlockAdded[change.Block].Expand(change.Added);
    m_LeftFaces = static_cast<uint8_t>(m_LeftFaces | change.LeftWholeFaces);
}

void InstanceBoundsBlocks::NoteChange(uint32_t row, const Mathematics::AABB& oldBox, const Mathematics::AABB& newBox)
{
    BlockChange change;
    if (Classify(row, oldBox, newBox, change))
        Merge(change);
}

void InstanceBoundsBlocks::Apply(uint32_t rowCount)
{
    // New boxes widen their blocks and the whole box. A stale block keeps a face that a row left.
    for (const uint32_t block : m_NotedBlocks)
    {
        m_BlockState[block] = static_cast<uint8_t>(m_BlockState[block] & ~kNoted);
        m_BlockBoxes[block].Expand(m_BlockAdded[block]);
        m_Box.Expand(m_BlockAdded[block]);
        m_BlockAdded[block] = Mathematics::AABB::Empty();
    }
    m_NotedBlocks.clear();
    // Rows past the table were removed: their blocks hold no row.
    const uint32_t tableBlocks = BlockCountFor(rowCount);
    for (uint32_t block = tableBlocks; block < m_TableBlocks; ++block)
    {
        m_BlockBoxes[block] = Mathematics::AABB::Empty();
        m_BlockState[block] = 0u;
    }
    m_RowCount = rowCount;
    m_TableBlocks = tableBlocks;
}

const Mathematics::AABB& InstanceBoundsBlocks::RefitBox(FunctionRef<Mathematics::AABB(uint32_t)> rowBox)
{
    assert(m_NotedBlocks.empty() && "InstanceBoundsBlocks: Apply the noted rows before RefitBox");
    // Without a row that left a face of the whole box, every face is still held: it only grew.
    if (m_LeftFaces != 0u)
        RefitLeftFaces(rowBox);
    m_LeftFaces = 0u;
    return m_Box;
}

void InstanceBoundsBlocks::RefitLeftFaces(FunctionRef<Mathematics::AABB(uint32_t)> rowBox)
{
    // Round 1: the union of the blocks that are not stale is exact. Round 2: a stale block holds a
    // superset of its rows. For each left face, read the stale blocks that reach past it, farthest first.
    Mathematics::AABB exact = Mathematics::AABB::Empty();
    m_StaleBlocks.clear();
    for (uint32_t block = 0; block < m_TableBlocks; ++block)
    {
        if ((m_BlockState[block] & kStale) != 0u)
            m_StaleBlocks.push_back(block);
        else
            exact.Expand(m_BlockBoxes[block]);
    }
    for (uint32_t face = 0; face < kFaceCount; ++face)
        if ((m_LeftFaces & (1u << face)) != 0u)
            ReadBlocksPastFace(face, Reach(exact, face), rowBox);
    for (const uint32_t block : m_StaleBlocks)
        exact.Expand(m_BlockBoxes[block]);
    m_Box = exact;
    m_UnionRebuilds.fetch_add(1u, std::memory_order_relaxed);
}

void InstanceBoundsBlocks::ReadBlocksPastFace(uint32_t face, float reached,
                                              FunctionRef<Mathematics::AABB(uint32_t)> rowBox)
{
    // A block box holds its rows, so once the farthest unread block reaches no farther than the rows
    // read, the face is exact.
    std::sort(m_StaleBlocks.begin(), m_StaleBlocks.end(), [this, face](uint32_t a, uint32_t b)
              { return Reach(m_BlockBoxes[a], face) > Reach(m_BlockBoxes[b], face); });
    uint64_t blockRebuilds = 0;
    uint64_t rowsRead = 0;
    for (const uint32_t block : m_StaleBlocks)
    {
        if (!(Reach(m_BlockBoxes[block], face) > reached))
            break;
        if ((m_BlockState[block] & kStale) != 0u)
        {
            Mathematics::AABB blockBox = Mathematics::AABB::Empty();
            const uint32_t first = block * kBlockRows;
            const uint32_t end = std::min(m_RowCount, first + kBlockRows);
            for (uint32_t row = first; row < end; ++row)
                blockBox.Expand(rowBox(row));
            m_BlockBoxes[block] = blockBox;
            m_BlockState[block] = static_cast<uint8_t>(m_BlockState[block] & ~kStale);
            rowsRead += end - first;
            ++blockRebuilds;
        }
        reached = std::max(reached, Reach(m_BlockBoxes[block], face));
    }
    m_BlockRebuilds.fetch_add(blockRebuilds, std::memory_order_relaxed);
    m_RowsRead.fetch_add(rowsRead, std::memory_order_relaxed);
}

InstanceBoundsBlocks::Work InstanceBoundsBlocks::GetWork() const
{
    return {m_BlockRebuilds.load(std::memory_order_relaxed), m_RowsRead.load(std::memory_order_relaxed),
            m_UnionRebuilds.load(std::memory_order_relaxed)};
}

} // namespace GameEngine::Rendering
