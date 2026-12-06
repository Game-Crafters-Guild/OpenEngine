#pragma once

#include "TerrainECS/PlanarHeightfieldEditCursor.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::TerrainECS
{

/// The terrain skyline of one eye along a horizontal azimuth: the highest elevation the terrain
/// reaches seen from the eye, as a TANGENT (rise over run), kept across frames.
///
/// This answers "is the sun behind a hill" independently of the frame. A screen-space depth probe
/// cannot: it is gated on the sun projecting inside the viewport, so a sun one degree outside the
/// frame edge is unoccludable by definition. The skyline is a property of the terrain and the eye,
/// so it holds on- and off-frame and past any shadow-cascade distance.
///
/// Each station is a 32-bit offset from its ring's anchor, the exact eye where the ring was sampled.
/// A ring is sampled again when the eye or the azimuth moves past the tolerance, a station when the
/// terrain under it changes, so each kept station stays within the tolerance. Main thread only.
class TerrainSkyline
{
public:
    /// The value Tangent returns when there is no terrain to see: not "flat", but "this term has
    /// nothing to say", which a caller treats as fully visible.
    static constexpr float32 kNoSkyline = -1.0e30f;

    /// The skyline from `eye` along azimuth (dirX, dirZ) over `maxDistance` meters, with stations
    /// `stepMeters` apart (floored to the terrain's lattice: a finer step interpolates between the
    /// same two corners twice), each kept while it stays within `angularTolerance` radians of the
    /// march's line.
    float32 Tangent(const SurfaceHeightQuery& query, const Mathematics::WorldPosition& eye, float32 dirX,
                    float32 dirZ, float32 maxDistance, float32 stepMeters, float32 angularTolerance);

    /// The stations the last Tangent call sampled.
    uint32 LastSampleCount() const { return m_LastSampleCount; }

private:
    // Stations [First, First + Count), sampled from the eye at Anchor along (DirX, DirZ).
    struct Ring
    {
        uint32 First = 0;
        uint32 Count = 0;
        Mathematics::WorldPosition Anchor;
        float32 DirX = 0.0f;
        float32 DirZ = 0.0f;
        bool Sampled = false;
    };

    // What every kept height depends on besides the pages and the edits: another value means
    // another terrain, placement or march, and every station is sampled again.
    struct TerrainKey
    {
        uint64 WholeMap = 0; // SurfaceHeightQuery::WholeMapIdentity
        uint64 Source = 0;
        float64 OriginX = 0.0; // the footprint corner, exact
        float64 OriginZ = 0.0;
        float32 SizeX = 0.0f;
        float32 SizeZ = 0.0f;
        float32 OriginY = 0.0f;
        float32 HeightScale = 0.0f;
        float32 Step = 0.0f;
        float32 MaxDistance = 0.0f;

        bool operator==(const TerrainKey&) const = default;
    };

    // A changed rectangle's edges in world meters (x along X, y along Z), each widened outward by one
    // 32-bit step: a 32-bit edge can round to less than one step inside the true edge.
    struct WidenedRect
    {
        Mathematics::Vector2 Min;
        Mathematics::Vector2 Max;
    };

    void Clear();
    void WidenChangedRects();
    void Layout();
    void SampleStation(const SurfaceHeightQuery& query, const Ring& ring, uint32 station);
    void SampleRing(const SurfaceHeightQuery& query, uint32 ring, const Mathematics::WorldPosition& eye, float32 dirX,
                    float32 dirZ);
    uint32 SampleChangedStations(const SurfaceHeightQuery& query, const Ring& ring);
    float32 MaxTangent(const Mathematics::WorldPosition& eye) const;

    TerrainKey m_Key;
    std::vector<Ring> m_Rings;
    // Per station, every ring's stations in order: its offset in meters from its ring's Anchor and its
    // height (kUnsampledHeight where the query had none).
    std::vector<float32> m_StationOffsetX;
    std::vector<float32> m_StationOffsetZ;
    std::vector<float32> m_Height;
    PlanarHeightfieldEditCursor m_Edits;
    SurfaceHeightPageStamp m_Pages;
    std::vector<Mathematics::Rect> m_Changed; // this call's changed rectangles (reused)
    std::vector<WidenedRect> m_Widened;       // m_Changed, widened (reused)
    Mathematics::WorldPosition m_Eye;
    float32 m_Tangent = kNoSkyline;
    uint32 m_LastSampleCount = 0;
};

} // namespace GameEngine::TerrainECS
