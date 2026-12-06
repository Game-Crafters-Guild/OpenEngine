#pragma once

#include "TerrainECS/ZoneChunkTable.h"
#include "TerrainECS/ZonePayloadFormat.h"
#include "Types/Types.h"

#include <memory>

namespace GameEngine::TerrainECS
{

// Fills a new table, zeroed: the decode copies the .tzone rows in, the regrow and the tests write texel by texel.
class ZoneChunkTableBuilder
{
public:
    ZoneChunkTableBuilder(ZonePayloadFormat format, uint32 width, uint32 height);

    // The first byte of texel (x, z) of the table being built.
    uint8* Texel(uint32 x, uint32 z) { return const_cast<uint8*>(m_Table->TexelAt(x, z)); }

    // Copies `rowMajor` (Width * Height texels, the .tzone blob's layout) into the chunks.
    void CopyRows(const uint8* rowMajor);

    // The built table, unshared. The builder is empty after.
    std::shared_ptr<ZoneChunkTable> Finish() { return std::move(m_Table); }

private:
    friend struct ZoneTexelTestAccess;

    std::shared_ptr<ZoneChunkTable> m_Table;
};

} // namespace GameEngine::TerrainECS
