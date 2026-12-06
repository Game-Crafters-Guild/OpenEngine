#pragma once

#include "TerrainECS/ZoneChunkTable.h"
#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

class TerrainService;

/// Writes the texels of an unshared table. The first write to an inherited chunk copies that chunk; a
/// chunk the table made is written in place. Only the zone store (EditZoneTexels) and the tests' access make one.
class ZoneTexelWriter
{
public:
    uint32 Width() const { return m_Table.Width(); }
    uint32 Height() const { return m_Table.Height(); }

    /// The first byte of texel (x, z), writable.
    uint8* Texel(uint32 x, uint32 z);
    /// The SculptOffsetR32F offset of texel (x, z), writable.
    float32& Offset(uint32 x, uint32 z) { return *reinterpret_cast<float32*>(Texel(x, z)); }
    /// The PaintMaskR8 weight of texel (x, z), 0 to 255, writable.
    uint8& Mask(uint32 x, uint32 z) { return *Texel(x, z); }

private:
    friend class TerrainService;
    friend struct ZoneTexelTestAccess;

    explicit ZoneTexelWriter(ZoneChunkTable& table);

    ZoneChunkTable& m_Table;
};

} // namespace GameEngine::TerrainECS
