#include "TerrainECS/TerrainZonePayload.h"

#include "Logger/Logger.h"
#include "TerrainECS/ZoneTexelWriter.h"
#include "ZoneChunkTableBuilder.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>

namespace GameEngine::TerrainECS
{
namespace
{

// 'T','Z','O','N' little-endian. Bumped only on an incompatible layout change.
constexpr uint32 kZonePayloadMagic = 0x4E4F5A54u;
constexpr uint32 kZonePayloadVersion = 1u;

// Header: magic, version, format, width, height (5 x uint32).
constexpr std::size_t kHeaderBytes = 5 * sizeof(uint32);

void AppendU32(std::vector<uint8>& out, uint32 value)
{
    const std::size_t offset = out.size();
    out.resize(offset + sizeof(uint32));
    std::memcpy(out.data() + offset, &value, sizeof(uint32));
}

uint32 ReadU32(const uint8* data, std::size_t offset)
{
    uint32 value = 0;
    std::memcpy(&value, data + offset, sizeof(uint32));
    return value;
}

// Chunks that hold `rows` rows.
uint32 ChunksForRows(uint32 rows)
{
    return (rows + kZoneChunkRowMask) >> kZoneChunkRowShift;
}

// Rows of chunk `chunk` inside a zone `height` rows tall. They are one contiguous run of the chunk's bytes.
uint32 InBoundsRows(uint32 height, uint32 chunk)
{
    return std::min(kZoneChunkRows, height - (chunk << kZoneChunkRowShift));
}

// A chunk's cell hashes, combined. It first makes the hash of each cell a write cleared, over the cell's `rows`
// in-bounds rows and its columns before `width`: no padding row and no texel of another cell is read.
uint64 HashChunkCells(ZoneTexelChunk& chunk, uint32 rows, uint32 width, uint32 bytesPerTexel)
{
    if (chunk.Hashed)
        return chunk.Hash;
    const std::size_t rowBytes = static_cast<std::size_t>(width) * bytesPerTexel;
    uint64 fold = Hashing::kFnv1a64OffsetBasis;
    for (uint32 cell = 0; cell < chunk.CellHashes.size(); ++cell)
    {
        if (chunk.CellHashed[cell] == 0)
        {
            const uint32 firstColumn = cell << kZoneCellColumnShift;
            const std::size_t cellRowBytes =
                static_cast<std::size_t>(std::min(kZoneCellColumns, width - firstColumn)) * bytesPerTexel;
            const uint8* row = chunk.Bytes.data() + static_cast<std::size_t>(firstColumn) * bytesPerTexel;
            uint64 hash = Hashing::kFnv1a64OffsetBasis;
            for (uint32 r = 0; r < rows; ++r, row += rowBytes)
                hash = Hashing::Fnv1a64(row, cellRowBytes, hash);
            chunk.CellHashes[cell] = hash;
            chunk.CellHashed[cell] = 1;
        }
        fold = Hashing::Fnv1a64Value(fold, chunk.CellHashes[cell]);
    }
    chunk.Hash = fold;
    chunk.Hashed = true;
    return fold;
}

} // namespace

void ZoneChunkTable::CopyRowsTo(uint8* out) const
{
    const std::size_t rowBytes = static_cast<std::size_t>(m_Width) * m_BytesPerTexel;
    for (uint32 chunk = 0; chunk < m_ChunkCount; ++chunk)
        std::memcpy(out + static_cast<std::size_t>(chunk << kZoneChunkRowShift) * rowBytes, m_Texels[chunk],
                    InBoundsRows(m_Height, chunk) * rowBytes);
}

std::shared_ptr<ZoneChunkTable> ZoneChunkTable::MakeWritableSuccessor() const
{
    auto successor = std::make_shared<ZoneChunkTable>();
    *successor = *this;
    successor->m_Shared = false;
    std::fill(successor->m_Inherited.begin(), successor->m_Inherited.end(), uint8{1});
    successor->m_ContentHashed = false;
    return successor;
}

std::size_t ZoneChunkTable::BytesApartFrom(const ZoneChunkTable* base) const
{
    std::size_t bytes = 0;
    for (std::size_t chunk = 0; chunk < m_Chunks.size(); ++chunk)
    {
        const bool shared = base && chunk < base->m_Chunks.size() && base->m_Chunks[chunk] == m_Chunks[chunk];
        if (!shared)
            bytes += m_Chunks[chunk]->Bytes.size();
    }
    return bytes;
}

uint64 ZoneChunkTable::ContentHash() const
{
    assert(m_Shared && "hash a marked table only: its texels change no more");
    if (m_ContentHashed)
        return m_ContentHash;
    uint64 fold = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, kZoneChunkRows);
    fold = Hashing::Fnv1a64Value(fold, kZoneCellColumns);
    fold = Hashing::Fnv1a64Value(fold, static_cast<uint32>(m_Format));
    fold = Hashing::Fnv1a64Value(fold, m_Width);
    fold = Hashing::Fnv1a64Value(fold, m_Height);
    for (uint32 chunk = 0; chunk < m_ChunkCount; ++chunk)
        fold = Hashing::Fnv1a64Value(
            fold, HashChunkCells(*m_Chunks[chunk], InBoundsRows(m_Height, chunk), m_Width, m_BytesPerTexel));
    m_ContentHash = fold;
    m_ContentHashed = true;
    return fold;
}

ZoneChunkTableBuilder::ZoneChunkTableBuilder(ZonePayloadFormat format, uint32 width, uint32 height)
    : m_Table(std::make_shared<ZoneChunkTable>())
{
    ZoneChunkTable& table = *m_Table;
    table.m_Format = format;
    table.m_Width = width;
    table.m_Height = height;
    table.m_ChunkCount = ChunksForRows(height);
    table.m_BytesPerTexel = static_cast<uint32>(ZonePayloadBytesPerTexel(format));
    const std::size_t chunks = table.m_ChunkCount;
    const std::size_t chunkBytes = static_cast<std::size_t>(kZoneChunkRows) * width * table.m_BytesPerTexel;
    const std::size_t cells = (width + kZoneCellColumns - 1u) >> kZoneCellColumnShift;
    table.m_Chunks.resize(chunks);
    table.m_Inherited.assign(chunks, uint8{0});
    table.m_Texels.resize(chunks);
    for (std::size_t i = 0; i < chunks; ++i)
    {
        table.m_Chunks[i] = std::make_shared<ZoneTexelChunk>();
        table.m_Chunks[i]->Bytes.assign(chunkBytes, uint8{0});
        table.m_Chunks[i]->CellHashes.assign(cells, uint64{0});
        table.m_Chunks[i]->CellHashed.assign(cells, uint8{0});
        table.m_Texels[i] = table.m_Chunks[i]->Bytes.data();
    }
}

void ZoneChunkTableBuilder::CopyRows(const uint8* rowMajor)
{
    const ZoneChunkTable& table = *m_Table;
    const std::size_t rowBytes = static_cast<std::size_t>(table.m_Width) * table.m_BytesPerTexel;
    for (uint32 chunk = 0; chunk < table.m_ChunkCount; ++chunk)
        std::memcpy(table.m_Texels[chunk], rowMajor + static_cast<std::size_t>(chunk << kZoneChunkRowShift) * rowBytes,
                    InBoundsRows(table.m_Height, chunk) * rowBytes);
}

ZoneTexelWriter::ZoneTexelWriter(ZoneChunkTable& table) : m_Table(table)
{
    assert(!table.IsShared() && "a shared table never changes: write to its successor");
}

uint8* ZoneTexelWriter::Texel(uint32 x, uint32 z)
{
    assert(!m_Table.IsShared() && "a writer kept past a gather: get a new one from EditZoneTexels");
    const std::size_t chunk = z >> kZoneChunkRowShift;
    if (m_Table.m_Inherited[chunk] != 0)
    {
        m_Table.m_Chunks[chunk] = std::make_shared<ZoneTexelChunk>(*m_Table.m_Chunks[chunk]);
        m_Table.m_Texels[chunk] = m_Table.m_Chunks[chunk]->Bytes.data();
        m_Table.m_Inherited[chunk] = 0;
    }
    // The copy keeps the inherited cell hashes; the written cell's hash, the chunk's combined value and the table's key
    // are made again. A key needs a marked table and a writer an unmarked one: no write follows a key.
    ZoneTexelChunk& written = *m_Table.m_Chunks[chunk];
    written.CellHashed[x >> kZoneCellColumnShift] = 0;
    written.Hashed = false;
    m_Table.m_ContentHashed = false;
    return const_cast<uint8*>(m_Table.TexelAt(x, z));
}

TerrainZonePayload::TerrainZonePayload(const TerrainZonePayload& other)
    : DataVersion(other.DataVersion), DirtyLog(other.DirtyLog), NeedsSave(other.NeedsSave), LeftByUndo(other.LeftByUndo),
      m_Texels(other.m_Texels)
{
    if (m_Texels)
        m_Texels->MarkShared();
}

TerrainZonePayload& TerrainZonePayload::operator=(const TerrainZonePayload& other)
{
    if (this != &other)
        *this = TerrainZonePayload(other);
    return *this;
}

void TerrainZonePayload::Allocate(ZonePayloadFormat format, uint32 width, uint32 height)
{
    Install(ZoneChunkTableBuilder(format, width, height).Finish());
}

void TerrainZonePayload::Install(std::shared_ptr<ZoneChunkTable> table)
{
    m_Texels = std::move(table);
}

std::size_t TerrainZonePayload::TexelBytesApartFrom(const TerrainZonePayload& base) const
{
    return m_Texels ? m_Texels->BytesApartFrom(base.m_Texels.get()) : 0u;
}

std::vector<uint8> EncodeZonePayload(const TerrainZonePayload& payload)
{
    const std::size_t dataBytes =
        payload.m_Texels ? payload.TexelCount() * ZonePayloadBytesPerTexel(payload.Format()) : 0;

    std::vector<uint8> out;
    out.reserve(kHeaderBytes + dataBytes);
    AppendU32(out, kZonePayloadMagic);
    AppendU32(out, kZonePayloadVersion);
    AppendU32(out, static_cast<uint32>(payload.Format()));
    AppendU32(out, payload.Width());
    AppendU32(out, payload.Height());

    const std::size_t offset = out.size();
    out.resize(offset + dataBytes);
    if (dataBytes > 0)
        payload.m_Texels->CopyRowsTo(out.data() + offset);
    return out;
}

bool DecodeZonePayload(const uint8* data, std::size_t size, TerrainZonePayload& out)
{
    if (data == nullptr || size < kHeaderBytes)
        return false;
    if (ReadU32(data, 0) != kZonePayloadMagic || ReadU32(data, sizeof(uint32)) != kZonePayloadVersion)
        return false;

    const uint32 formatRaw = ReadU32(data, 2 * sizeof(uint32));
    const uint32 width = ReadU32(data, 3 * sizeof(uint32));
    const uint32 height = ReadU32(data, 4 * sizeof(uint32));
    if (formatRaw > static_cast<uint32>(kLastZonePayloadFormat))
        return false;
    // Cap dimensions before any width*height math so a crafted header can't
    // overflow the texel count or force a huge allocation.
    if (width > kMaxZoneDimension || height > kMaxZoneDimension)
        return false;

    const auto format = static_cast<ZonePayloadFormat>(formatRaw);
    const std::size_t dataBytes = static_cast<std::size_t>(width) * height * ZonePayloadBytesPerTexel(format);
    if (size - kHeaderBytes < dataBytes)
        return false;

    // A colour value or weight that is NaN or infinite would paint a wrong colour or erase what the
    // map holds under the zone, so the payload is refused whole.
    if (format == ZonePayloadFormat::ColorRGBA32F)
    {
        for (std::size_t i = 0; i < dataBytes / sizeof(float32); ++i)
        {
            float32 value = 0.0f;
            std::memcpy(&value, data + kHeaderBytes + i * sizeof(float32), sizeof(float32));
            if (!std::isfinite(value))
            {
                Logger::Log::Warning("Terrain zone payload: texel {} of a color zone holds NaN or infinity. Delete the "
                                     "zone's .tzone file so the zone loads empty.",
                                     i / kZonePayloadColorChannels);
                return false;
            }
        }
    }
    ZoneChunkTableBuilder builder(format, width, height);
    if (dataBytes > 0)
        builder.CopyRows(data + kHeaderBytes);
    TerrainZonePayload decoded;
    decoded.Install(builder.Finish());
    out = std::move(decoded);
    return true;
}

} // namespace GameEngine::TerrainECS
