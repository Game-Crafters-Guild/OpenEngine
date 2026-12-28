#include "TerrainECS/Planet/PlanetPageRequester.h"

#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3F64.h"
#include "PageWedge.h"
#include "Types/Types.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <limits>
#include <numbers>

namespace GameEngine::TerrainECS
{
namespace
{

// Directions, and offsets from the planet's center.
using Mathematics::Vector3F64;

// The angle between two directions, accurate at every size.
float64 AngleBetween(const Vector3F64& a, const Vector3F64& b)
{
    return Math::Atan2(Vector3F64::Cross(a, b).Length(), Vector3F64::Dot(a, b));
}

// The unit direction of level-0 sample (x, z) of `face`: the direction the page's samples use.
Vector3F64 SampleDirection(uint8 face, uint32 x, uint32 z, uint32 samples)
{
    const Vector3F64 wide(PageStreaming::EqualAngleSampleDirection(face, x, z, samples));
    return wide * (1.0 / wide.Length());
}

// The angle from unit direction `u` to the shorter great-circle arc from `a` to `b`, whose plane
// has the unit normal `normal` along a x b.
float64 AngleToArc(const Vector3F64& u, const Vector3F64& a, const Vector3F64& b, const Vector3F64& normal)
{
    const float64 offPlane = Vector3F64::Dot(u, normal);
    const Vector3F64 inPlane = u - normal * offPlane;
    if (inPlane.Length() > 0.0 && Vector3F64::Dot(Vector3F64::Cross(a, inPlane), normal) >= 0.0 &&
        Vector3F64::Dot(Vector3F64::Cross(inPlane, b), normal) >= 0.0)
        return std::asin(std::min(std::abs(offPlane), 1.0));
    return std::min(AngleBetween(u, a), AngleBetween(u, b));
}

// A page's geometry on the sphere: its corners in order around it (its sides great-circle arcs,
// less than a hemisphere), each side's unit normal, its height shell and its texel.
struct PageShape
{
    std::array<Vector3F64, 4> Corners;
    std::array<Vector3F64, 4> SideNormals; ///< along Corners[side] x Corners[side + 1]
    float64 Winding = 1.0;               ///< +1 when the region lies along the side normals, else -1
    float64 Low = 0.0;                   ///< R + the page's lowest height
    float64 High = 0.0;                  ///< R + the page's highest height
    float64 PointReach = 0.0;            ///< acos(floor / High): the horizon's reach past the floor
    float64 WidthAngle = 0.0;            ///< the angle of its longest side: the page's width on the sphere
    float32 Texel = 0.0f;
    uint64 LastFrame = 0;                ///< the last Build that visited the page
};

// The angle from unit direction `u` to the page's region: 0 inside.
float64 AngleToRegion(const Vector3F64& u, const PageShape& shape)
{
    bool inside = true;
    for (uint32 side = 0; side < 4u && inside; ++side)
        inside = shape.Winding * Vector3F64::Dot(shape.SideNormals[side], u) >= 0.0;
    if (inside)
        return 0.0;
    float64 nearest = std::numeric_limits<float64>::max();
    for (uint32 side = 0; side < 4u; ++side)
        nearest = std::min(nearest, AngleToArc(u, shape.Corners[side], shape.Corners[(side + 1u) % 4u],
                                               shape.SideNormals[side]));
    return nearest;
}

// The geometry of `address` on `planet`, whose floor sphere has radius `floorRadius`.
PageShape BuildPageShape(const PageStreaming::PageAddress& address, const PlanetPageRequestTerrain& planet,
                         float64 floorRadius)
{
    const uint32 samples = planet.FaceSamples;
    const uint32 span = PageStreaming::kPageOwnedSamples << address.Level;
    // The last page of a row owns only the face's last sample: its region is the last interval.
    const uint32 x1 = std::min(address.X * span + span, samples - 1u);
    const uint32 z1 = std::min(address.Z * span + span, samples - 1u);
    const uint32 x0 = std::min(address.X * span, x1 - 1u);
    const uint32 z0 = std::min(address.Z * span, z1 - 1u);
    PageShape shape;
    std::array<Vector3F64, 4>& corners = shape.Corners;
    corners = {SampleDirection(address.Face, x0, z0, samples), SampleDirection(address.Face, x1, z0, samples),
               SampleDirection(address.Face, x1, z1, samples), SampleDirection(address.Face, x0, z1, samples)};
    for (uint32 side = 0; side < 4u; ++side)
    {
        const Vector3F64 across = Vector3F64::Cross(corners[side], corners[(side + 1u) % 4u]);
        shape.SideNormals[side] = across * (1.0 / across.Length());
    }
    // The winding is read against the region's own center, so the antipode is never inside.
    const Vector3F64 center = corners[0] + corners[2];
    shape.Winding = Vector3F64::Dot(shape.SideNormals[0], center) >= 0.0 ? 1.0 : -1.0;
    const PageStreaming::PageHeightRange heights = planet.Heights->PlanetPageHeightRange(address);
    shape.Low = planet.ReferenceRadius + heights.Min;
    shape.High = planet.ReferenceRadius + heights.Max;
    shape.PointReach = std::acos(std::clamp(floorRadius / shape.High, -1.0, 1.0));
    // The largest level-0 sample spacing along the page's sides, at its highest radius.
    const float64 alongX = std::max(AngleBetween(corners[0], corners[1]), AngleBetween(corners[3], corners[2])) /
                           static_cast<float64>(std::max(x1 - x0, 1u));
    const float64 alongZ = std::max(AngleBetween(corners[0], corners[3]), AngleBetween(corners[1], corners[2])) /
                           static_cast<float64>(std::max(z1 - z0, 1u));
    shape.Texel = static_cast<float32>(std::max(alongX, alongZ) * shape.High);
    for (uint32 side = 0; side < 4u; ++side)
        shape.WidthAngle = std::max(shape.WidthAngle, AngleBetween(corners[side], corners[(side + 1u) % 4u]));
    return shape;
}

// True when the page's region meets the wedge of a camera over unit direction `up`, `angleToRegion`
// from the region, with `right` and `ahead` its ground frame (planets design 3.5). The gnomonic map
// from the foot keeps the great-circle sides straight, so the planar corner test holds on the map.
bool RegionMeetsWedge(const PageShape& shape, const Vector3F64& up, float64 angleToRegion, const Vector3F64& right,
                      const Vector3F64& ahead, float32 cosReach)
{
    if (angleToRegion <= static_cast<float64>(kPageWedgeFootPages) * shape.WidthAngle)
        return true;
    std::array<Mathematics::Vector2, 4> corners;
    for (uint32 corner = 0; corner < 4u; ++corner)
    {
        const float64 height = Vector3F64::Dot(shape.Corners[corner], up);
        if (height <= 0.0)
            return true; // a corner past the foot's hemisphere: the map does not hold the region
        const Vector3F64 mapped = shape.Corners[corner] * (1.0 / height);
        corners[corner] = Mathematics::Vector2(static_cast<float32>(Vector3F64::Dot(mapped, right)),
                                               static_cast<float32>(Vector3F64::Dot(mapped, ahead)));
    }
    return FootprintMeetsWedge(corners, Mathematics::Vector2(0.0f, 1.0f), cosReach);
}

uint64 PageKey(const PageStreaming::PageAddress& address)
{
    return static_cast<uint64>(address.Face) << 56u | static_cast<uint64>(address.Level) << 48u |
           static_cast<uint64>(address.X) << 24u | static_cast<uint64>(address.Z);
}

// The cache holds at most this many times the pages one Build visits; past it, the pages the last
// Build did not visit are dropped.
constexpr std::size_t kShapeCacheWorkingSets = 4u;

// The bisection steps that bring a radius interval to the precision of a float64.
constexpr int kRadiusBisectionSteps = 64;

} // namespace

uint32 PlanetFaceSamples(float64 referenceRadius, float32 level0Texel)
{
    if (!(referenceRadius > 0.0) || !(level0Texel > 0.0f))
        return 0;
    const float64 intervals = std::ceil(0.5 * std::numbers::pi * referenceRadius / static_cast<float64>(level0Texel));
    if (intervals >= static_cast<float64>(PageStreaming::kPageStoreMaxSamplesPerAxis))
        return 0;
    // The power of two that leaves at most kPageOwnedSamples intervals, then the fewest of those.
    uint64 power = 1u;
    while (static_cast<float64>(power * PageStreaming::kPageOwnedSamples) < intervals)
        power *= 2u;
    const uint64 multiple = std::max<uint64>(static_cast<uint64>(std::ceil(intervals / static_cast<float64>(power))), 4u);
    const uint64 samples = multiple * power + 1u;
    return samples > PageStreaming::kPageStoreMaxSamplesPerAxis ? 0u : static_cast<uint32>(samples);
}

uint64 LargestPlanetRadius(uint32 samples, float32 level0Texel)
{
    if (!(level0Texel > 0.0f))
        return 0;
    // PlanetFaceSamples grows with the radius until it is 0. Past samples x 2 x texel / pi a face has
    // more than `samples` samples, so the bisection starts at twice that.
    float64 inside = 0.0;
    float64 outside = 4.0 * static_cast<float64>(samples) * level0Texel / std::numbers::pi;
    for (int step = 0; step < kRadiusBisectionSteps; ++step)
    {
        const float64 radius = 0.5 * (inside + outside);
        const uint32 faceSamples = PlanetFaceSamples(radius, level0Texel);
        (faceSamples == 0u || faceSamples > samples ? outside : inside) = radius;
    }
    return static_cast<uint64>(std::floor(inside));
}

struct PlanetPageRequester::Camera
{
    Vector3F64 Position;
    float64 Length = 0.0;
    float64 FloorAngle = 0.0; ///< acos(f / |c|)
    bool UnderFloor = false;  ///< |c| <= f: the camera reaches every page
    // The wedge in the plane tangent at the foot: Ahead is the forward in it, Right is across it.
    Vector3F64 Right;
    Vector3F64 Ahead;
    float32 CosReach = -1.0f;
    bool EveryBearing = true;
};

struct PlanetPageRequester::PageShapes
{
    FastHashMap<uint64, PageShape> Pages;
    uint64 Frame = 0;
    std::size_t Visited = 0; ///< the pages this Build visited
};

PlanetPageRequester::PlanetPageRequester()
    : m_Shapes(std::make_unique<PageShapes>())
{
}

PlanetPageRequester::~PlanetPageRequester() = default;
PlanetPageRequester::PlanetPageRequester(PlanetPageRequester&&) noexcept = default;
PlanetPageRequester& PlanetPageRequester::operator=(PlanetPageRequester&&) noexcept = default;

void PlanetPageRequester::Configure(const PlanetPageRequestTerrain& planet, PageRequestArea area)
{
    m_Planet = planet;
    m_Area = area;
    m_Shapes->Pages.clear();
    assert(planet.Heights && planet.Heights->FaceCount() == PageStreaming::kPageStoreMaxFaces &&
           planet.Heights->Levels().front().SamplesX == planet.FaceSamples &&
           "a planet's requester reads its page heights from its generator");
    m_Levels = PageStreaming::BuildPageStoreLevels(planet.FaceSamples, planet.FaceSamples);
    float32 lowest = 0.0f;
    const uint8 top = static_cast<uint8>(m_Levels.size() - 1u);
    for (uint8 face = 0; face < PageStreaming::kPageStoreMaxFaces; ++face)
        lowest = std::min(lowest, planet.Heights->PlanetPageHeightRange(PageStreaming::PageAddress{face, top, 0, 0}).Min);
    m_FloorRadius = planet.ReferenceRadius + lowest;
    const float64 level0Arc = 0.5 * std::numbers::pi / static_cast<float64>(std::max(planet.FaceSamples, 2u) - 1u);
    m_FirstPinned = FirstPinnedPageLevel(m_Levels, PageStreaming::kPageStoreMaxFaces,
                                         static_cast<float32>(level0Arc * planet.ReferenceRadius), planet.CacheSlots);
    m_Built = false;
}

PlanetPageRequester::Camera PlanetPageRequester::PrepareCamera(const PageRequestCamera& view) const
{
    Camera camera;
    camera.Position = Vector3F64(view.Position.X, view.Position.Y, view.Position.Z);
    camera.Length = camera.Position.Length();
    camera.UnderFloor = camera.Length <= m_FloorRadius;
    if (!camera.UnderFloor)
        camera.FloorAngle = std::acos(m_FloorRadius / camera.Length);
    // No direction, a view straight up or down, or a reach of pi or more: every bearing.
    const float32 reach = view.HorizontalHalfFov + kPageWedgeMarginRadians;
    if (!view.HasDirection || !(camera.Length > 0.0) || reach >= std::numbers::pi_v<float32>)
        return camera;
    const Vector3F64 up = camera.Position * (1.0 / camera.Length);
    const Vector3F64 forward(view.Forward);
    const float64 along = Vector3F64::Dot(forward, up);
    const Vector3F64 ground = forward - up * along;
    const float64 groundLength = ground.Length();
    if (groundLength < static_cast<float64>(kPageWedgeMinForward))
        return camera;
    camera.Ahead = ground * (1.0 / groundLength);
    camera.Right = Vector3F64::Cross(up, camera.Ahead);
    camera.CosReach = Math::Cos(reach);
    camera.EveryBearing = false;
    return camera;
}

bool PlanetPageRequester::NearestReach(const PageStreaming::PageAddress& address, PageRequestArea area,
                                       float32& outDistance, float32& outTexel)
{
    const auto [entry, added] = m_Shapes->Pages.try_emplace(PageKey(address));
    PageShape& shape = entry->second;
    if (added)
        shape = BuildPageShape(address, m_Planet, m_FloorRadius);
    if (shape.LastFrame != m_Shapes->Frame)
        ++m_Shapes->Visited;
    shape.LastFrame = m_Shapes->Frame;
    outTexel = shape.Texel;

    float64 nearest = std::numeric_limits<float64>::max();
    for (const Camera& camera : m_Cameras)
    {
        const Vector3F64 up = camera.Length > 0.0 ? camera.Position * (1.0 / camera.Length) : shape.Corners[0];
        const float64 angle = AngleToRegion(up, shape);
        if (!camera.UnderFloor && angle > camera.FloorAngle + shape.PointReach)
            continue;
        if (area == PageRequestArea::Wedge && !camera.EveryBearing &&
            !RegionMeetsWedge(shape, up, angle, camera.Right, camera.Ahead, camera.CosReach))
            continue;
        // The nearest point at that angle: the radius nearest the camera's foot, within the shell.
        const float64 cosine = std::cos(angle);
        const float64 radius = std::clamp(camera.Length * cosine, shape.Low, shape.High);
        const float64 squared = camera.Length * camera.Length + radius * radius - 2.0 * camera.Length * radius * cosine;
        nearest = std::min(nearest, std::sqrt(std::max(squared, 0.0)));
    }
    outDistance = static_cast<float32>(std::min(nearest, static_cast<float64>(std::numeric_limits<float32>::max())));
    return nearest != std::numeric_limits<float64>::max();
}

void PlanetPageRequester::Walk(std::span<const PageRequestCamera> cameras, const PageLevelView& view,
                               std::vector<PageStreaming::PageWant>& out)
{
    out.clear();
    if (m_Levels.empty() || cameras.empty())
        return;
    ++m_Shapes->Frame;
    m_Shapes->Visited = 0;
    m_Cameras.clear();
    for (const PageRequestCamera& camera : cameras)
        m_Cameras.push_back(PrepareCamera(camera));

    // Every page of the pinned levels on every face, coarsest first; the walk descends from the
    // finest pinned level, and a page enters the list only after its parent (closed under parents).
    m_Frontier.clear();
    float32 distance = 0.0f;
    float32 texel = 0.0f;
    for (uint8 face = 0; face < PageStreaming::kPageStoreMaxFaces; ++face)
        for (uint32 level = static_cast<uint32>(m_Levels.size()); level-- > m_FirstPinned;)
            for (uint32 z = 0; z < m_Levels[level].PagesZ; ++z)
                for (uint32 x = 0; x < m_Levels[level].PagesX; ++x)
                {
                    const PageStreaming::PageAddress address{face, static_cast<uint8>(level), x, z};
                    NearestReach(address, PageRequestArea::Disc, distance, texel);
                    out.push_back(PageStreaming::PageWant{address, distance, true});
                    if (level == m_FirstPinned)
                        m_Frontier.push_back(address);
                }

    while (!m_Frontier.empty())
    {
        const PageStreaming::PageAddress page = m_Frontier.back();
        m_Frontier.pop_back();
        if (page.Level == 0)
            continue;
        if (!NearestReach(page, m_Area, distance, texel) ||
            GeometryPageLevel(distance, texel, view) >= static_cast<float32>(page.Level))
            continue; // under every camera's horizon, or content with this level or coarser
        const PageStreaming::PageStoreLevel& finer = m_Levels[page.Level - 1u];
        for (uint32 dz = 0; dz < 2u; ++dz)
            for (uint32 dx = 0; dx < 2u; ++dx)
            {
                const PageStreaming::PageAddress child{page.Face, static_cast<uint8>(page.Level - 1u),
                                                       2u * page.X + dx, 2u * page.Z + dz};
                if (child.X >= finer.PagesX || child.Z >= finer.PagesZ)
                    continue;
                if (!NearestReach(child, m_Area, distance, texel) ||
                    GeometryPageLevel(distance, texel, view) >= static_cast<float32>(page.Level))
                    continue;
                out.push_back(PageStreaming::PageWant{child, distance, false});
                m_Frontier.push_back(child);
            }
    }

    m_PagesWalked += m_Shapes->Visited;
    if (m_Shapes->Pages.size() > kShapeCacheWorkingSets * m_Shapes->Visited)
    {
        const uint64 frame = m_Shapes->Frame;
        erase_if(m_Shapes->Pages, [frame](const auto& page) { return page.second.LastFrame != frame; });
    }
}

bool PlanetPageRequester::Build(std::span<const PageRequestCamera> cameras, const PageLevelView& view,
                                std::vector<PageStreaming::PageWant>& out)
{
    PageSlotFit fit;
    return BuildWithinSlots(cameras, view, kNoSlotLimit, out, fit);
}

bool PlanetPageRequester::BuildWithinSlots(std::span<const PageRequestCamera> cameras, const PageLevelView& view,
                                           uint32 slots, std::vector<PageStreaming::PageWant>& out, PageSlotFit& fit)
{
    // A parked camera asks for the same set: the walks depend only on these and Configure, never on
    // which pages are resident.
    if (m_Built && view == m_BuiltView && slots == m_BuiltSlots &&
        std::ranges::equal(cameras, m_BuiltCameras, SamePageCamera))
        return false;
    m_Built = true;
    m_BuiltView = view;
    m_BuiltSlots = slots;
    m_BuiltCameras.assign(cameras.begin(), cameras.end());
    Walk(cameras, view, out);
    fit = PageSlotFit{0u, static_cast<uint32>(out.size())};
    PageLevelView coarser = view;
    for (; out.size() > slots && fit.Passes < m_Levels.size(); ++fit.Passes)
    {
        coarser.TargetPixels *= 2.0f;
        Walk(cameras, coarser, out);
    }
    return true;
}

} // namespace GameEngine::TerrainECS
