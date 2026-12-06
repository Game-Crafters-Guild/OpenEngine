// An archetype table refuses a chunk past its limit: the add throws std::length_error that names the
// archetype's components and the limit, and the table keeps its rows, chunks and memory. The test checks the
// table alone, with a low limit set through ArchetypeTableTestAccess so that two chunks reach it.

#include "ECS/Archetype/ArchetypeTable.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace GameEngine::ECS
{
struct ArchetypeTableTestAccess
{
    static void SetChunkLimit(ArchetypeTable& table, uint32_t limit) { table.m_ChunkLimit = limit; }
    static std::size_t GetAllocatedChunkCount(const ArchetypeTable& table) { return table.m_ChunkMemory.size(); }
    static std::size_t GetColumnVersionCount(const ArchetypeTable& table) { return table.m_ColumnVersions.size(); }
    static uint32_t GetDefaultChunkLimit() { return ArchetypeTable::kChunkLimit; }
};
} // namespace GameEngine::ECS

namespace
{
using namespace GameEngine;
using namespace GameEngine::ECS;

struct ChunkLimitPayload { float X = 0.0f; float Y = 0.0f; };

TEST(ChunkLimit, AnAddPastTheLimitThrowsAndTheTableChangesNothing)
{
    World world(nullptr);
    world.RegisterComponents<ChunkLimitPayload>();
    const std::array metas{ComponentMeta{GetComponentTypeId<ChunkLimitPayload>(),
                                         static_cast<uint32_t>(sizeof(ChunkLimitPayload)),
                                         static_cast<uint32_t>(alignof(ChunkLimitPayload))}};
    ArchetypeTable table(metas);
    ArchetypeTableTestAccess::SetChunkLimit(table, 2);
    const uint32_t rows = table.GetLayout().Capacity * 2;
    for (uint32_t index = 1; index <= rows; ++index)
        table.AddEntity(EntityHandle(index, 1));
    ASSERT_EQ(table.GetChunkCount(), 2u);
    const std::size_t allocatedChunks = ArchetypeTableTestAccess::GetAllocatedChunkCount(table);
    const std::size_t columnVersions = ArchetypeTableTestAccess::GetColumnVersionCount(table);

    std::string message;
    try
    {
        table.AddEntity(EntityHandle(rows + 1, 1));
    }
    catch (const std::length_error& error)
    {
        message = error.what();
    }
    EXPECT_NE(message.find("ChunkLimitPayload"), std::string::npos) << message;
    EXPECT_NE(message.find("limit of 2 chunks"), std::string::npos) << message;
    EXPECT_NE(message.find("hold " + FormatGroupedInteger(rows) + " entities"), std::string::npos) << message;
    const std::array more{EntityHandle(rows + 1, 1)};
    EXPECT_THROW(table.AddEntities(more), std::length_error);
    EXPECT_EQ(table.GetChunkCount(), 2u);
    EXPECT_EQ(table.GetEntityCount(), rows);
    EXPECT_EQ(ArchetypeTableTestAccess::GetAllocatedChunkCount(table), allocatedChunks);
    EXPECT_EQ(ArchetypeTableTestAccess::GetColumnVersionCount(table), columnVersions);

    // An add that fits in the last chunk needs no new chunk, so the limit does not refuse it.
    table.RemoveEntity(EntityLocation{0, 0});
    const EntityLocation location = table.AddEntity(EntityHandle(rows + 1, 1));
    EXPECT_EQ(location.ChunkIndex, 1u);
    EXPECT_EQ(table.GetEntityCount(), rows);
}

// An archetype holds 524,288 chunks of 16 KB: 8 GiB of rows. The check fills no chunk.
TEST(ChunkLimit, AnArchetypeHolds524288Chunks)
{
    EXPECT_EQ(ArchetypeTableTestAccess::GetDefaultChunkLimit(), 524'288u);
}

// A slot record keeps every chunk index under the chunk limit and every row of a 16 KB chunk.
TEST(ChunkLimit, ASlotRecordKeepsAChunkIndexPast65535)
{
    for (const EntityLocation location : {EntityLocation{65'536u, 2'045u}, EntityLocation{524'287u, 0u}})
    {
        EntityMetadata record;
        record.SetLocation(location);
        EXPECT_EQ(record.GetLocation().ChunkIndex, location.ChunkIndex);
        EXPECT_EQ(record.GetLocation().IndexInChunk, location.IndexInChunk);
    }
}

} // namespace
