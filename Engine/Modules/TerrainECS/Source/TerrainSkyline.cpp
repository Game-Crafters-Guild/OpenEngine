#include "TerrainSkyline.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine::TerrainECS
{

namespace
{

// A station's height where the query had none (outside the footprint, or no page yet).
constexpr float32 kUnsampledHeight = -1.0e30f;

// Clamps the step from below so a degenerate lattice cannot spin the march.
constexpr float32 kMinimumStepMeters = 0.25f;

// How far two unit azimuths are apart, as the sine of the angle between them; 2 when they point
// more than a right angle apart.
float32 TurnBetween(float32 ax, float32 az, float32 bx, float32 bz)
{
    if (ax * bx + az * bz <= 0.0f)
        return 2.0f;
    return std::abs(ax * bz - az * bx);
}

} // namespace

void TerrainSkyline::WidenChangedRects()
{
    constexpr float32 kDown = -std::numeric_limits<float32>::infinity();
    constexpr float32 kUp = std::numeric_limits<float32>::infinity();
    m_Widened.clear();
    for (const Mathematics::Rect& rect : m_Changed)
        m_Widened.push_back(WidenedRect{{std::nextafter(rect.X, kDown), std::nextafter(rect.Y, kDown)},
                                        {std::nextafter(rect.Right(), kUp), std::nextafter(rect.Bottom(), kUp)}});
}

void TerrainSkyline::Clear()
{
    m_Key = TerrainKey{};
    m_Rings.clear();
    m_StationOffsetX.clear();
    m_StationOffsetZ.clear();
    m_Height.clear();
}

void TerrainSkyline::Layout()
{
    // Station i sits at (i + 1) x step; ring k holds stations [2^k - 1, 2^(k+1) - 1), the distances
    // [step x 2^k, step x 2^(k+1)).
    const uint32 stations = static_cast<uint32>(std::floor(m_Key.MaxDistance / m_Key.Step));
    m_Rings.clear();
    for (uint32 first = 0; first < stations; first = first * 2u + 1u)
        m_Rings.push_back(Ring{first, std::min(first + 1u, stations - first)});
    m_StationOffsetX.assign(stations, 0.0f);
    m_StationOffsetZ.assign(stations, 0.0f);
    m_Height.assign(stations, kUnsampledHeight);
}

void TerrainSkyline::SampleStation(const SurfaceHeightQuery& query, const Ring& ring, uint32 station)
{
    SurfaceHeightSample sample;
    const Mathematics::Vector3 offset(m_StationOffsetX[station], 0.0f, m_StationOffsetZ[station]);
    const bool sampled = query.SampleHeight(ring.Anchor + offset, SurfaceHeightPolicy::AcceptCoarse, sample);
    m_Height[station] = sampled ? sample.Height : kUnsampledHeight;
}

void TerrainSkyline::SampleRing(const SurfaceHeightQuery& query, uint32 ringIndex,
                                const Mathematics::WorldPosition& eye, float32 dirX, float32 dirZ)
{
    Ring& ring = m_Rings[ringIndex];
    ring.Anchor = eye;
    ring.DirX = dirX;
    ring.DirZ = dirZ;
    ring.Sampled = true;
    for (uint32 station = ring.First; station < ring.First + ring.Count; ++station)
    {
        const float32 distance = static_cast<float32>(station + 1u) * m_Key.Step;
        m_StationOffsetX[station] = dirX * distance;
        m_StationOffsetZ[station] = dirZ * distance;
        SampleStation(query, ring, station);
    }
    m_LastSampleCount += ring.Count;
}

uint32 TerrainSkyline::SampleChangedStations(const SurfaceHeightQuery& query, const Ring& ring)
{
    uint32 sampled = 0;
    for (uint32 station = ring.First; station < ring.First + ring.Count; ++station)
    {
        const float64 x = ring.Anchor.X + static_cast<float64>(m_StationOffsetX[station]);
        const float64 z = ring.Anchor.Z + static_cast<float64>(m_StationOffsetZ[station]);
        const bool changed = std::any_of(m_Widened.begin(), m_Widened.end(), [x, z](const WidenedRect& rect) {
            return x >= rect.Min.x && x <= rect.Max.x && z >= rect.Min.y && z <= rect.Max.y;
        });
        if (!changed)
            continue;
        SampleStation(query, ring, station);
        ++sampled;
    }
    return sampled;
}

float32 TerrainSkyline::MaxTangent(const Mathematics::WorldPosition& eye) const
{
    float32 best = kNoSkyline;
    bool sampledAny = false;
    const float32 nearest = 0.5f * m_Key.Step;
    for (const Ring& ring : m_Rings)
    {
        // The run from the eye is the anchor's offset from the eye plus the station's offset: both are
        // the size of the march, so they hold in 32 bits at any distance from the world origin.
        const Mathematics::Vector3 anchorFromEye = ring.Anchor - eye;
        for (uint32 station = ring.First; station < ring.First + ring.Count; ++station)
        {
            if (m_Height[station] == kUnsampledHeight)
                continue; // outside the footprint or no page yet: not ground, so the march learns nothing here
            const float32 dx = anchorFromEye.x + m_StationOffsetX[station];
            const float32 dz = anchorFromEye.z + m_StationOffsetZ[station];
            const float32 distance = std::max(std::sqrt(dx * dx + dz * dz), nearest);
            const float32 rise = static_cast<float32>(static_cast<float64>(m_Height[station]) - eye.Y);
            best = std::max(best, rise / distance);
            sampledAny = true;
        }
    }
    return sampledAny ? best : kNoSkyline;
}

float32 TerrainSkyline::Tangent(const SurfaceHeightQuery& query, const Mathematics::WorldPosition& eye, float32 dirX,
                                float32 dirZ, float32 maxDistance, float32 stepMeters, float32 angularTolerance)
{
    m_LastSampleCount = 0;
    const float32 dirLength = std::sqrt(dirX * dirX + dirZ * dirZ);
    if (!query.IsValid() || maxDistance <= 0.0f || dirLength < 1e-6f)
    {
        Clear();
        return m_Tangent = kNoSkyline;
    }
    const float32 nx = dirX / dirLength;
    const float32 nz = dirZ / dirLength;

    const float32 lattice = std::min(query.LatticeSpacingX(), query.LatticeSpacingZ());
    const TerrainKey key{query.WholeMapIdentity(),
                         query.Edits().Source,
                         query.FootprintOriginX(),
                         query.FootprintOriginZ(),
                         query.FootprintSizeX(),
                         query.FootprintSizeZ(),
                         query.OriginY(),
                         query.HeightScale(),
                         std::max({stepMeters, lattice, kMinimumStepMeters}),
                         maxDistance};

    // Another terrain, placement or march, or a page record that no longer reaches back to the last
    // call: every station is sampled again. Otherwise the rectangles the terrain changed in since.
    m_Changed.clear();
    bool sampleAll = key != m_Key;
    if (sampleAll)
    {
        m_Key = key;
        Layout();
        m_Edits.Reset(query);
    }
    else
    {
        m_Edits.CollectEdits(query, m_Changed);
        sampleAll = !query.CollectPageChanges(m_Pages, m_Changed);
    }
    m_Pages = query.PageStamp();
    WidenChangedRects();

    for (uint32 ringIndex = 0; ringIndex < m_Rings.size(); ++ringIndex)
    {
        const Ring& ring = m_Rings[ringIndex];
        const float32 allowed = angularTolerance * static_cast<float32>(ring.First + 1u) * m_Key.Step;
        const Mathematics::Vector3 moved = eye - ring.Anchor;
        const bool stale = sampleAll || !ring.Sampled || moved.x * moved.x + moved.z * moved.z > allowed * allowed ||
                           TurnBetween(nx, nz, ring.DirX, ring.DirZ) > angularTolerance;
        if (stale)
            SampleRing(query, ringIndex, eye, nx, nz);
        else if (!m_Widened.empty())
            m_LastSampleCount += SampleChangedStations(query, ring);
    }

    if (m_LastSampleCount == 0 && eye == m_Eye)
        return m_Tangent;
    m_Eye = eye;
    return m_Tangent = MaxTangent(eye);
}

} // namespace GameEngine::TerrainECS
