#pragma once

#include "Mathematics/Interpolation.h"
#include "TerrainECS/ZoneChunkTable.h"
#include "Types/Types.h"

#include <cstddef>
#include <memory>

namespace GameEngine::TerrainECS
{

/// The four texels a bilinear sample reads, texel centers on the UV corners: 00, 10, 01, 11; valid while the view lives.
struct ZoneBilinearCorners
{
    const uint8* Texels[4];
    float32 Tx;
    float32 Tz;
};

/// A reader's hold on a zone's texels: one shared reference to its table. Its constructor marks the table,
/// so a later write makes a new table and the view keeps reading the texels it took.
class ZoneTexelView
{
public:
    ZoneTexelView() = default;
    explicit ZoneTexelView(const std::shared_ptr<ZoneChunkTable>& table) : m_Table(table)
    {
        if (table)
            table->MarkShared();
    }

    bool IsLoaded() const { return m_Table != nullptr; }
    const ZoneChunkTable* Table() const { return m_Table.get(); }
    uint32 Width() const { return m_Table ? m_Table->Width() : 0u; }
    uint32 Height() const { return m_Table ? m_Table->Height() : 0u; }

    const uint8* TexelAt(uint32 x, uint32 z) const { return m_Table->TexelAt(x, z); }

    /// At UV (u, v) in [0, 1], clamped. Corners whose two rows are in one chunk are offsets from one texel;
    /// corners across a chunk's last row each resolve their own chunk.
    ZoneBilinearCorners BilinearCorners(float32 u, float32 v) const
    {
        const uint32 width = m_Table->Width();
        const uint32 height = m_Table->Height();
        u = Math::Clamp01(u);
        v = Math::Clamp01(v);
        const float32 fx = u * static_cast<float32>(width - 1);
        const float32 fz = v * static_cast<float32>(height - 1);
        const uint32 x0 = static_cast<uint32>(fx);
        const uint32 z0 = static_cast<uint32>(fz);
        const uint32 x1 = x0 + 1 < width ? x0 + 1 : width - 1;
        const uint32 z1 = z0 + 1 < height ? z0 + 1 : height - 1;
        const float32 tx = fx - static_cast<float32>(x0);
        const float32 tz = fz - static_cast<float32>(z0);
        // z1 - z0 is 0 or 1: both rows are in one chunk when no bit at or above the row shift differs.
        if ((z0 ^ z1) < kZoneChunkRows)
        {
            const std::size_t bytesPerTexel = m_Table->BytesPerTexel();
            const uint8* texel00 = m_Table->TexelAt(x0, z0);
            const std::size_t dx = (x1 - x0) * bytesPerTexel;
            const std::size_t dz = static_cast<std::size_t>(z1 - z0) * width * bytesPerTexel;
            return {{texel00, texel00 + dx, texel00 + dz, texel00 + dz + dx}, tx, tz};
        }
        return {{m_Table->TexelAt(x0, z0), m_Table->TexelAt(x1, z0), m_Table->TexelAt(x0, z1), m_Table->TexelAt(x1, z1)},
                tx,
                tz};
    }

    /// A SculptOffsetR32F zone's offset at UV (u, v).
    float32 SampleOffset(float32 u, float32 v) const
    {
        const ZoneBilinearCorners c = BilinearCorners(u, v);
        const float32 s00 = *reinterpret_cast<const float32*>(c.Texels[0]);
        const float32 s10 = *reinterpret_cast<const float32*>(c.Texels[1]);
        const float32 s01 = *reinterpret_cast<const float32*>(c.Texels[2]);
        const float32 s11 = *reinterpret_cast<const float32*>(c.Texels[3]);
        const float32 s0 = s00 + c.Tx * (s10 - s00);
        const float32 s1 = s01 + c.Tx * (s11 - s01);
        return s0 + c.Tz * (s1 - s0);
    }

    /// A PaintMaskR8 zone's weight at UV (u, v), 0 to 1.
    float32 SampleMask(float32 u, float32 v) const
    {
        constexpr float32 kInv255 = 1.0f / 255.0f;
        const ZoneBilinearCorners c = BilinearCorners(u, v);
        const float32 s00 = *c.Texels[0] * kInv255;
        const float32 s10 = *c.Texels[1] * kInv255;
        const float32 s01 = *c.Texels[2] * kInv255;
        const float32 s11 = *c.Texels[3] * kInv255;
        const float32 s0 = s00 + c.Tx * (s10 - s00);
        const float32 s1 = s01 + c.Tx * (s11 - s01);
        return s0 + c.Tz * (s1 - s0);
    }

private:
    std::shared_ptr<const ZoneChunkTable> m_Table;
};

} // namespace GameEngine::TerrainECS
