#pragma once

#include "TerrainECS/TerrainZonePayload.h"
#include "TerrainECS/ZoneTexelWriter.h"
#include "ZoneChunkTableBuilder.h"

#include <algorithm>

#include <cstddef>
#include <cstring>
#include <vector>

namespace GameEngine::TerrainECS
{
// The tests' access to the zone texel classes: the payload's table, a writer, the key's unhashed cells and the padding.
struct ZoneTexelTestAccess
{
    // The payload's table without a view, so the read marks nothing; null until a table is installed.
    static const ZoneChunkTable* Table(const TerrainZonePayload& payload) { return payload.m_Texels.get(); }
    static ZoneChunkTable* Table(TerrainZonePayload& payload) { return payload.m_Texels.get(); }

    // Makes a writer as the zone store does, for an unshared table the test built.
    static ZoneTexelWriter MakeWriter(ZoneChunkTable& table) { return ZoneTexelWriter(table); }

    // The cells whose hash the next ContentHash makes.
    static uint32 UnhashedCells(const ZoneChunkTable& table)
    {
        std::size_t cells = 0;
        for (const std::shared_ptr<ZoneTexelChunk>& chunk : table.m_Chunks)
            cells += static_cast<std::size_t>(std::count(chunk->CellHashed.begin(), chunk->CellHashed.end(), uint8{0}));
        return static_cast<uint32>(cells);
    }

    // Sets every padding byte (the last chunk's rows past the last row) to `value`.
    static void FillPadding(ZoneChunkTableBuilder& builder, uint8 value)
    {
        const ZoneChunkTable& table = *builder.m_Table;
        if (table.m_ChunkCount == 0)
            return;
        const uint32 last = table.m_ChunkCount - 1;
        const std::size_t rowBytes = static_cast<std::size_t>(table.m_Width) * table.m_BytesPerTexel;
        const uint32 rows = std::min(kZoneChunkRows, table.m_Height - (last << kZoneChunkRowShift));
        std::memset(table.m_Texels[last] + rows * rowBytes, value, (kZoneChunkRows - rows) * rowBytes);
    }
};
} // namespace GameEngine::TerrainECS

// Test access to a payload's texels by row-major index, i = z * Width + x. A write needs an unshared table:
// a payload the test built and did not copy, never one the store holds (the store writes through EditZoneTexels).
namespace TestZoneTexels
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

inline uint8* TexelBytes(TerrainZonePayload& p, std::size_t i)
{
    ZoneTexelWriter writer = ZoneTexelTestAccess::MakeWriter(*ZoneTexelTestAccess::Table(p));
    return writer.Texel(static_cast<uint32>(i % p.Width()), static_cast<uint32>(i / p.Width()));
}

inline const uint8* TexelBytes(const TerrainZonePayload& p, std::size_t i)
{
    return ZoneTexelTestAccess::Table(p)->TexelAt(static_cast<uint32>(i % p.Width()), static_cast<uint32>(i / p.Width()));
}

inline float32& Offset(TerrainZonePayload& p, std::size_t i) { return *reinterpret_cast<float32*>(TexelBytes(p, i)); }
inline float32 Offset(const TerrainZonePayload& p, std::size_t i) { return *reinterpret_cast<const float32*>(TexelBytes(p, i)); }
inline uint8& Mask(TerrainZonePayload& p, std::size_t i) { return *TexelBytes(p, i); }
inline uint8 Mask(const TerrainZonePayload& p, std::size_t i) { return *TexelBytes(p, i); }

// Channel i % kZonePayloadColorChannels of texel i / kZonePayloadColorChannels.
inline float32& Color(TerrainZonePayload& p, std::size_t i)
{
    return reinterpret_cast<float32*>(TexelBytes(p, i / kZonePayloadColorChannels))[i % kZonePayloadColorChannels];
}
inline float32 Color(const TerrainZonePayload& p, std::size_t i)
{
    return reinterpret_cast<const float32*>(TexelBytes(p, i / kZonePayloadColorChannels))[i % kZonePayloadColorChannels];
}

// Every value of every texel: a float per channel for the float formats, a byte for a mask.
template <class T>
void Fill(TerrainZonePayload& p, T value)
{
    const std::size_t values = ZonePayloadBytesPerTexel(p.Format()) / sizeof(T);
    for (std::size_t i = 0; i < p.TexelCount(); ++i)
        for (std::size_t c = 0; c < values; ++c)
            reinterpret_cast<T*>(TexelBytes(p, i))[c] = value;
}

// The texels row-major, as the .tzone blob holds them.
template <class T>
std::vector<T> Rows(const TerrainZonePayload& p)
{
    const ZoneChunkTable* table = ZoneTexelTestAccess::Table(p);
    std::vector<T> rows(table ? p.TexelCount() * ZonePayloadBytesPerTexel(p.Format()) / sizeof(T) : 0);
    if (table)
        table->CopyRowsTo(reinterpret_cast<uint8*>(rows.data()));
    return rows;
}

// A view of a new table holding `rows` (row-major, the .tzone layout).
template <class T>
ZoneTexelView ViewOfRows(ZonePayloadFormat format, uint32 width, uint32 height, const std::vector<T>& rows)
{
    ZoneChunkTableBuilder builder(format, width, height);
    builder.CopyRows(reinterpret_cast<const uint8*>(rows.data()));
    return ZoneTexelView(builder.Finish());
}
} // namespace TestZoneTexels
