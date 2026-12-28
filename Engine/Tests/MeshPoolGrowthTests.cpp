// Tests for the sizes of the mesh pools (MeshPoolGrowth.h): the room that a large scene leaves unused, the number of
// pools that it makes, and an upload that is larger than a pool.

#include <gtest/gtest.h>

#include "Engine/Rendering/MeshPoolGrowth.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{

struct UploadClass
{
    uint32_t Uploads = 0;
    uint64_t MeanSize = 0; // vertices of a vertex layout, bytes of an index stream
};

struct RecordedStream
{
    uint32_t BytesPerUnit = 1;
    std::vector<UploadClass> Classes;
};

// The 9,621 mesh uploads of a large scene in size classes, recorded in a Player: one row for each vertex layout.
const std::vector<RecordedStream> kRecordedVertices = {
    {48, {{2600, 448}, {2748, 1935}, {1114, 7996}, {519, 30143}, {77, 99851}}},
    {64, {{506, 450}, {313, 2117}, {230, 7712}, {91, 31008}, {55, 155'834}}},
    {72, {{45, 255}, {20, 2674}, {16, 11156}, {16, 32010}}},
    {32, {{16, 224}, {16, 2154}, {28, 9223}, {14, 25895}}},
    {48, {{888, 569}, {8, 1777}, {4, 12430}, {1, 43424}}},
    {88, {{116, 374}, {38, 2162}, {29, 7588}, {6, 28486}, {1, 80808}}},
    {72, {{4, 261}, {5, 2164}, {18, 11043}, {8, 31406}}},
    {56, {{31, 534}, {7, 1680}, {8, 11450}}},
    {104, {{2, 3922}, {6, 6002}}},
    {120, {{2, 3706}, {5, 5290}}},
    {112, {{4, 5241}}},
    {96, {{3, 4715}}},
    {72, {{3, 262}}},
};

// The index streams of the same uploads: one row for each vertex layout and index width.
const std::vector<RecordedStream> kRecordedIndexBytes = {
    {1, {{2422, 3362}, {3472, 20113}, {1059, 171'541}, {38, 620'893}}},
    {1, {{67, 2'047'456}}},
    {1, {{47, 1'934'070}}},
    {1, {{515, 3943}, {410, 28426}, {218, 152'264}, {5, 627'876}}},
    {1, {{18, 2077}, {25, 31984}, {31, 167'634}}},
    {1, {{47, 1995}, {27, 27159}, {23, 185'304}}},
    {1, {{769, 2760}, {128, 10460}, {4, 176'592}}},
    {1, {{114, 3189}, {63, 29540}, {12, 143'913}}},
    {1, {{7, 1714}, {8, 36028}, {20, 123'065}}},
    {1, {{29, 5318}, {11, 19456}, {6, 108'167}}},
    {1, {{1, 784'728}}},
    {1, {{8, 15256}}},
    {1, {{7, 13296}}},
    {1, {{4, 14309}}},
    {1, {{3, 13076}}},
    {1, {{3, 2024}}},
};

struct PoolTotals
{
    uint64_t HeldBytes = 0;
    uint64_t UnusedBytes = 0;
    uint64_t Pools = 0;
};

// Fills the pools of each stream as MeshGPURegistry does: the first pool that is not full and has room
// takes the upload.
PoolTotals LoadScene(std::span<const RecordedStream> streams, MeshPoolSizes sizes)
{
    struct Pool
    {
        uint64_t Size = 0;
        uint64_t Free = 0;
    };

    PoolTotals totals;
    for (const RecordedStream& stream : streams)
    {
        std::vector<Pool> pools;
        const uint32_t rounds = std::ranges::max(stream.Classes, {}, &UploadClass::Uploads).Uploads;
        for (uint32_t round = 0; round < rounds; ++round)
        {
            for (const auto& [uploads, size] : stream.Classes)
            {
                if (round >= uploads)
                    continue;
                auto pool = std::ranges::find_if(pools, [size](const Pool& candidate)
                {
                    return !IsMeshPoolFull(candidate.Size, candidate.Size - candidate.Free) && candidate.Free >= size;
                });
                if (pool == pools.end())
                {
                    const uint64_t poolSize = NextMeshPoolSize(sizes, pools.empty() ? 0u : pools.back().Size, size);
                    pool = pools.insert(pools.end(), {poolSize, poolSize});
                }
                pool->Free -= size;
            }
        }
        for (const Pool& pool : pools)
        {
            totals.HeldBytes += pool.Size * stream.BytesPerUnit;
            totals.UnusedBytes += pool.Free * stream.BytesPerUnit;
        }
        totals.Pools += pools.size();
    }
    return totals;
}

} // namespace

TEST(MeshPoolGrowth, ALargeSceneLeavesLessThanThreeTenthsOfItsPoolMemoryUnused)
{
    const PoolTotals vertices = LoadScene(kRecordedVertices, kVertexPoolSizes);
    EXPECT_LT(vertices.UnusedBytes * 10u, vertices.HeldBytes * 3u);
    const PoolTotals indices = LoadScene(kRecordedIndexBytes, kIndexPoolSizes);
    EXPECT_LT(indices.UnusedBytes * 10u, indices.HeldBytes * 3u);
}

// A draw binds one vertex pool group and one index pool, so each more of them can split a batch.
TEST(MeshPoolGrowth, ALargeSceneMakesFewPools)
{
    EXPECT_LE(LoadScene(kRecordedVertices, kVertexPoolSizes).Pools, 30u);
    EXPECT_LE(LoadScene(kRecordedIndexBytes, kIndexPoolSizes).Pools, 38u);
}

TEST(MeshPoolGrowth, AnUploadLargerThanTheLargestPoolGetsAPoolOfItsOwnWithRoomToGrow)
{
    constexpr uint64_t kUpload = kVertexPoolSizes.Largest + 1u;
    constexpr uint64_t kPool = kVertexPoolSizes.Largest / 4u * 5u;
    EXPECT_EQ(NextMeshPoolSize(kVertexPoolSizes, 0u, kUpload), kPool);
    EXPECT_EQ(NextMeshPoolSize(kVertexPoolSizes, kVertexPoolSizes.First, kUpload), kPool);
    EXPECT_EQ(NextMeshPoolSize(kVertexPoolSizes, 0u, kPool), kPool);
    EXPECT_EQ(NextMeshPoolSize(kVertexPoolSizes, kPool, 3u), kVertexPoolSizes.Largest);
}
