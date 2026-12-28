#pragma once

#include "Mathematics/Geometry.h"
#include "Types/FunctionRef.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace GameEngine::Rendering
{

/**
 * The exact world box over a table of rows, with one box for each block of kBlockRows rows. A block's box is
 * exact, or a superset while the block is stale (a row left one of its faces). Note rows and Apply after each
 * change. RefitBox reads a stale block's rows only when a row left a face of the whole box since the last refit.
 */
class InstanceBoundsBlocks
{
  public:
    /// Rows in one block. A read of a stale block reads kBlockRows rows, and a refit of the whole
    /// box reads every block box: 128 keeps both terms small for row tables of 10^4 to 10^6 rows
    /// (a row read costs several block box reads).
    static constexpr uint32_t kBlockRows = 128u;

    /// The change of one row to its block, as Classify gives it.
    struct BlockChange
    {
        uint32_t Block = 0;
        Mathematics::AABB Added = Mathematics::AABB::Empty();
        /// The row left a face of its block's box, so the block becomes stale.
        bool LeftBlockFace = false;
        /// The faces of the whole box that the row left, one bit for each face.
        uint8_t LeftWholeFaces = 0;

        /// Adds `other`, the change of another row of the same block.
        void Combine(const BlockChange& other);
    };

    /// Monotonic counts of the work that RefitBox did since creation.
    struct Work
    {
        uint64_t BlockRebuilds = 0;
        uint64_t RowsRead = 0;
        uint64_t UnionRebuilds = 0;
    };

    /// Sizes the block arrays for `rowCapacity` rows. It allocates only when the capacity grows.
    void Reserve(size_t rowCapacity);
    /// Empties every block and the whole box. Keeps the storage.
    void Clear();

    /// The change that a row makes to its block when its box goes from `oldBox` to `newBox`.
    /// False when the row changes nothing. Reads only the boxes that Apply and RefitBox write, so
    /// concurrent threads can call it while neither runs.
    bool Classify(uint32_t row, const Mathematics::AABB& oldBox, const Mathematics::AABB& newBox,
                  BlockChange& change) const;
    /// Records a change for the next Apply. Call it from one thread at a time.
    void Merge(const BlockChange& change);
    /// Classify and Merge for one row on one thread.
    void NoteChange(uint32_t row, const Mathematics::AABB& oldBox, const Mathematics::AABB& newBox);

    /// Widens the block boxes and the whole box with the noted rows, and empties the blocks past a table
    /// of `rowCount` rows. Reads no row. Call it after each change, so that Classify compares with the
    /// boxes as of the change before.
    void Apply(uint32_t rowCount);

    /// Returns the union of the boxes of all rows (empty when no row has a box). When a row left a face of the
    /// whole box since the last refit, it first reads the stale blocks that can hold that face. `rowBox(i)`
    /// gives the box of row i (empty for a row that does not count). Apply the noted rows first.
    const Mathematics::AABB& RefitBox(FunctionRef<Mathematics::AABB(uint32_t)> rowBox);
    /// Safe to read from any thread.
    Work GetWork() const;

  private:
    void RefitLeftFaces(FunctionRef<Mathematics::AABB(uint32_t)> rowBox);
    // Reads the stale blocks that reach past `reached` on `face`, farthest first, until the face is exact.
    void ReadBlocksPastFace(uint32_t face, float reached, FunctionRef<Mathematics::AABB(uint32_t)> rowBox);

    // One box per block. Only Apply and RefitBox write it, so Classify can read it from many threads.
    std::vector<Mathematics::AABB> m_BlockBoxes;
    // The new boxes noted for each block since the last Apply.
    std::vector<Mathematics::AABB> m_BlockAdded;
    // The noted bit (since the last Apply) and the stale bit of each block.
    std::vector<uint8_t> m_BlockState;
    // The blocks noted since the last Apply, each once.
    std::vector<uint32_t> m_NotedBlocks;
    // The stale blocks of the table during a refit.
    std::vector<uint32_t> m_StaleBlocks;
    // The faces of the whole box that rows left since the last refit, measured against the box of their change.
    uint8_t m_LeftFaces = 0;
    // The rows of the table and the blocks that hold them, as of the last Apply.
    uint32_t m_RowCount = 0;
    uint32_t m_TableBlocks = 0;
    // Holds every row box and block box of the table; equals the union of the row boxes after RefitBox.
    Mathematics::AABB m_Box = Mathematics::AABB::Empty();

    std::atomic<uint64_t> m_BlockRebuilds{0};
    std::atomic<uint64_t> m_RowsRead{0};
    std::atomic<uint64_t> m_UnionRebuilds{0};
};

} // namespace GameEngine::Rendering
