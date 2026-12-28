#pragma once

#include "TerrainECS/DirtyRegionLog.h"
#include "TerrainECS/ZonePayloadFormat.h"
#include "TerrainECS/ZoneTexelView.h"
#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <cstddef>
#include <memory>
#include <vector>

namespace GameEngine::TerrainECS
{

// Upper bound on a decoded payload's dimensions. Guards DecodeZonePayload
// against a crafted header whose width*height would overflow or force an
// enormous allocation; well above any brush-authored zone (auto-grow caps at
// ~1k texels/axis).
constexpr uint32 kMaxZoneDimension = 8192;

// One zone's payload, owned by TerrainService and keyed by the zone component's
// payload GUID. Its version and its dirty texel log live here, not on the ECS component:
// a brush stroke changes only this store, and the bake repairs only the stroke's footprint.
struct TerrainZonePayload
{
    // The store's edit epoch at the payload's last change; a version never repeats, across all payloads.
    // 0 until the payload enters the store.
    uint64 DataVersion = 0;

    // The texel rect of each change, by version: a dab logs its rect, a whole replacement logs the
    // whole payload, so a reader of a version before that replacement repairs the whole footprint.
    DirtyRegionLog DirtyLog;

    // Set when the payload changed and the editor should coalesce a save.
    bool NeedsSave = false;

    // Set when the undo of a stroke took this payload from its zone: until a zone names it again, it holds no stroke.
    bool LeftByUndo = false;

    TerrainZonePayload() = default;
    // A copy is a second holder of the table: it marks the table, so the store's next write makes a new one.
    TerrainZonePayload(const TerrainZonePayload& other);
    TerrainZonePayload& operator=(const TerrainZonePayload& other);
    TerrainZonePayload(TerrainZonePayload&&) noexcept = default;
    TerrainZonePayload& operator=(TerrainZonePayload&&) noexcept = default;

    /// The installed table's format and size: SculptOffsetR32F and 0 x 0 while no table is installed.
    ZonePayloadFormat Format() const { return m_Texels ? m_Texels->Format() : ZonePayloadFormat::SculptOffsetR32F; }
    uint32 Width() const { return m_Texels ? m_Texels->Width() : 0u; }
    uint32 Height() const { return m_Texels ? m_Texels->Height() : 0u; }

    bool IsSculpt() const { return Format() == ZonePayloadFormat::SculptOffsetR32F; }
    std::size_t TexelCount() const { return static_cast<std::size_t>(Width()) * Height(); }

    /// Installs a new zeroed table. A holder of the old table keeps reading it.
    void Allocate(ZonePayloadFormat format, uint32 width, uint32 height);

    /// Installs `table`. The payload's format and size are the table's.
    void Install(std::shared_ptr<ZoneChunkTable> table);

    /// A hold on the texels: sculpt offsets in world units, paint weights 0 to 255, or color and weight,
    /// kZonePayloadColorChannels floats a texel. Every holder is a view, so every holder marks the table.
    ZoneTexelView TexelView() const { return ZoneTexelView(m_Texels); }

    /// The texel bytes of the chunks that `base` does not share: what this payload keeps in memory beside `base`,
    /// such as the chunks a stroke wrote. Every chunk's bytes when `base` holds no table; 0 with no table.
    std::size_t TexelBytesApartFrom(const TerrainZonePayload& base) const;

private:
    friend class TerrainService; // EditZoneTexels writes the table or its successor.
    friend struct ZoneTexelTestAccess;
    friend std::vector<uint8> EncodeZonePayload(const TerrainZonePayload& payload);

    // Null until a table is installed. A copy of the payload shares the table and marks it.
    std::shared_ptr<ZoneChunkTable> m_Texels;
};

// Serialize a payload to the .tzone blob format (magic + version + format +
// dims + row-major data). Round-trips exactly through DecodeZonePayload.
std::vector<uint8> EncodeZonePayload(const TerrainZonePayload& payload);

// Parse a .tzone blob into `out`. Returns false on a bad magic/version, a
// truncated buffer, a dimension/byte-count mismatch, or a colour payload holding
// a non-finite value (out is left unchanged).
bool DecodeZonePayload(const uint8* data, std::size_t size, TerrainZonePayload& out);

} // namespace GameEngine::TerrainECS
