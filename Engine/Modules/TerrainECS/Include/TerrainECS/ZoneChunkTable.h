#pragma once

#include "TerrainECS/ZonePayloadFormat.h"
#include "Types/Types.h"

#include <cstddef>
#include <memory>
#include <vector>

namespace GameEngine::TerrainECS
{

/// Zone texels live in chunks of kZoneChunkRows whole rows. Texel (x, z) is in chunk z >> kZoneChunkRowShift,
/// at row z & kZoneChunkRowMask of that chunk, column x.
inline constexpr uint32 kZoneChunkRowShift = 4u;
inline constexpr uint32 kZoneChunkRows = 1u << kZoneChunkRowShift;
inline constexpr uint32 kZoneChunkRowMask = kZoneChunkRows - 1u;

/// The surface key hashes a chunk in cells of kZoneCellColumns columns. Texel (x, z) is in cell x >> kZoneCellColumnShift
/// of its chunk. The last cell of a row ends at the zone's width.
inline constexpr uint32 kZoneCellColumnShift = 6u;
inline constexpr uint32 kZoneCellColumns = 1u << kZoneCellColumnShift;

/// The texels of one chunk: kZoneChunkRows rows of the zone's width, row-major. A row past the zone's last
/// row is padding: no reader samples it, and the encoder does not write it. The key's hashes are fields apart
/// from the texels: a job reads only Bytes. Only the frame's caller writes them: the key makes them, a write clears them.
struct ZoneTexelChunk
{
    std::vector<uint8> Bytes;
    std::vector<uint64> CellHashes; ///< one a cell, over the cell's in-bounds texels
    std::vector<uint8> CellHashed;  ///< 1: CellHashes[i] holds cell i's hash
    uint64 Hash = 0;                ///< CellHashes combined
    bool Hashed = false;            ///< true: Hash combines the current CellHashes
};

/// A zone's texels: one shared reference a chunk. A second holder (a view, a payload copy) marks the table, and
/// a marked table and its chunks' texels never change. Only ZoneTexelWriter writes; a job never reads the mark.
class ZoneChunkTable
{
public:
    ZonePayloadFormat Format() const { return m_Format; }
    uint32 Width() const { return m_Width; }
    uint32 Height() const { return m_Height; }
    uint32 BytesPerTexel() const { return m_BytesPerTexel; }

    /// Set by a second holder: from now on this table and its chunks' texels do not change.
    void MarkShared() { m_Shared = true; }
    bool IsShared() const { return m_Shared; }

    /// The first byte of texel (x, z); x < Width(), z < Height().
    const uint8* TexelAt(uint32 x, uint32 z) const
    {
        return m_Texels[z >> kZoneChunkRowShift]
            + (static_cast<std::size_t>(z & kZoneChunkRowMask) * m_Width + x) * m_BytesPerTexel;
    }

    /// Writes the in-bounds texels row-major to `out`, Width() * Height() * BytesPerTexel() bytes: the .tzone blob's layout.
    void CopyRowsTo(uint8* out) const;

    /// A new unshared table that holds every chunk of this one, each marked inherited: the table a write
    /// to this shared table goes to. An inherited chunk keeps its hashes.
    std::shared_ptr<ZoneChunkTable> MakeWritableSuccessor() const;

    /// The texel bytes of the chunks that `base` does not hold at the same place: what this table keeps in memory
    /// beside `base`. Every chunk's bytes when `base` is null.
    std::size_t BytesApartFrom(const ZoneChunkTable* base) const;

    /// The texels' part of the surface store key: a marked table only, on the frame's caller only. A chunk keeps
    /// its cells' hashes, so a call after a dab hashes only the cells the dab wrote.
    uint64 ContentHash() const;

    ZoneChunkTable() = default;

private:
    friend class ZoneChunkTableBuilder;
    friend class ZoneTexelWriter;
    friend struct ZoneTexelTestAccess;

    // Only MakeWritableSuccessor copies a table: any other copy would be a holder that marks nothing.
    ZoneChunkTable(const ZoneChunkTable&) = default;
    ZoneChunkTable& operator=(const ZoneChunkTable&) = default;

    ZonePayloadFormat m_Format = ZonePayloadFormat::SculptOffsetR32F;
    uint32 m_Width = 0;
    uint32 m_Height = 0;
    uint32 m_ChunkCount = 0;
    uint32 m_BytesPerTexel = 0;
    std::vector<std::shared_ptr<ZoneTexelChunk>> m_Chunks;
    std::vector<uint8> m_Inherited; // 1: the chunk came from the table this one was made from
    std::vector<uint8*> m_Texels;    // m_Chunks[i]->Bytes.data()
    bool m_Shared = false;
    // The key's combined value, apart from the mark and the texels: a job reads neither. Made through a view, so mutable.
    mutable uint64 m_ContentHash = 0;
    mutable bool m_ContentHashed = false;
};

} // namespace GameEngine::TerrainECS
