#pragma once

#include <algorithm>
#include <cstdint>

namespace GameEngine::Rendering
{

// The sizes that a stream's pools take: the first pool, and the largest pool that growth makes.
struct MeshPoolSizes
{
    uint64_t First = 0;
    uint64_t Largest = 0;
};

// Vertices, because one vertex offset addresses every stream of a layout: the pools of a group all hold the same
// number. 16 MiB and 256 MiB at the 32-byte core stride.
inline constexpr MeshPoolSizes kVertexPoolSizes{512u << 10, 8u << 20};
// Bytes.
inline constexpr MeshPoolSizes kIndexPoolSizes{4u << 20, 64u << 20};

// The size of the pool that a stream adds for an upload that none of its pools has room for. lastSize is the size of
// the stream's newest pool, or 0 without one. An upload larger than sizes.Largest gets a pool of its own, rounded up to
// a quarter of sizes.Largest: the room lets the mesh grow a little without a new pool for each version of it.
constexpr uint64_t NextMeshPoolSize(MeshPoolSizes sizes, uint64_t lastSize, uint64_t uploadSize)
{
    if (uploadSize > sizes.Largest)
    {
        const uint64_t step = sizes.Largest / 4u;
        return (uploadSize + step - 1u) / step * step;
    }
    return std::max({sizes.First, std::min(lastSize * 2u, sizes.Largest), uploadSize});
}

// True when less than 1/256 of the pool is free: it takes no more uploads. The few small meshes that fit into the last
// gap would make one more pair of a vertex and an index pool, and a draw is split where its meshes lie in two pairs.
constexpr bool IsMeshPoolFull(uint64_t capacity, uint64_t used)
{
    return capacity - used < capacity / 256u;
}

} // namespace GameEngine::Rendering
