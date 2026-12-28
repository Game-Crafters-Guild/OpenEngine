#pragma once

#include "PageStreaming/PageCache.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "TerrainECS/TerrainCorner.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <algorithm>
#include <span>
#include <vector>

// The level rule of a terrain's height pages: which pyramid level each place on the terrain needs,
// from the CBT's own split rule, so a page is fetched at the level the geometry will use and no
// feedback pass is needed (design page-streaming §3.3).
//
// The planar CBT splits a facet while its projected edge exceeds t = TargetPixelError x H / 1080
// pixels, so the finest edge it asks for at distance d is d x t / f with f = (H / 2) / tan(vfov / 2).
// The geometry level is the continuous lambda = log2(d x t / (f x s0)), s0 the field's level-0
// texel: lambda 0 is level-0 detail, each whole step a level coarser. The CBT's own coarsening
// factors only make it coarser than this, so the rule over-fetches and never leaves a hole.
namespace GameEngine::TerrainECS
{

/// No level finer than this texel (meters) is pinned on a terrain that streams (design D5: a texel
/// size, not a level number; FirstPinnedPageLevel).
inline constexpr float32 kPinnedPageTexelMeters = 16.0f;

/// A pyramid of at most 1 / this of its height cache's slots is pinned whole (a small
/// terrain keeps everything it has resident and never streams). The cap is a
/// fraction of the profile's per-field slot budget (design D5), so it follows the profile: what one
/// small terrain may pin is bounded the same way whether the field's cache is the terrain's own or,
/// as D5's per-profile budgets allow, shared by several terrains; a quarter keeps three quarters of
/// that budget for streamed working sets. A terrain that streams pins its coarsest levels within the
/// same quarter (FirstPinnedPageLevel).
inline constexpr uint32 kPinWholePyramidCacheFraction = 4;

/// The rows TargetPixelError is stated at. The level rule depends on a view's rows only through
/// t / f, from which they cancel, so a caller without the render height states its view at these.
inline constexpr uint32 kPageLevelReferenceRows = 1080u;

/// The view constants of the level rule: f, the focal length in pixels, and t, the CBT's target edge
/// in pixels at this render height.
struct PageLevelView
{
    float32 FocalPixels = 0.0f;
    float32 TargetPixels = 0.0f;

    bool operator==(const PageLevelView&) const = default;
};

/// The level rule's view at a render height (pixels), vertical field of view (radians) and the
/// terrain's TargetPixelError (pixels at 1080 rows).
PageLevelView MakePageLevelView(uint32 renderHeight, float32 verticalFovRadians, float32 targetPixelError);

/// The continuous geometry level at `distance` meters for a field whose level-0 texel is
/// `level0Texel` meters: log2(distance x t / (f x s0)), unclamped (negative = finer than level 0).
float32 GeometryPageLevel(float32 distance, float32 level0Texel, const PageLevelView& view);

/// The weight of the parent level in a sample at continuous level `level`: 0 over the first three
/// quarters of a level's ring, a linear ramp to 1 over the last quarter, so the surface reaches the
/// parent exactly where the ring ends and nothing pops when the camera moves across it.
float32 PageParentBlend(float32 level);

/// A terrain's height pyramid as the level rule sees it, in world meters.
struct PageRequestTerrain
{
    TerrainCorner Corner;       ///< world position of level-0 sample (0, 0)
    /// World meters from level-0 sample 0 to the last along X: the size the GPU multiplies a UV by.
    float32 LatticeSizeX = 0.0f;
    float32 LatticeSizeZ = 0.0f;
    uint32 SamplesX = 0;        ///< level-0 samples
    uint32 SamplesZ = 0;
    float32 MinHeight = 0.0f;   ///< world height range of the whole field
    float32 MaxHeight = 0.0f;
    uint32 CacheSlots = 0;      ///< the slots of the field's height cache (the profile's budget)

    /// LatticeSizeX, or 0 on an axis of fewer than two samples, which has no texel and no footprint.
    float32 LatticeExtentX() const { return SamplesX < 2u ? 0.0f : LatticeSizeX; }
    float32 LatticeExtentZ() const { return SamplesZ < 2u ? 0.0f : LatticeSizeZ; }
    /// Meters between level-0 samples along X; 0 on an axis of fewer than two samples.
    float32 Level0TexelX() const { return LatticeExtentX() / static_cast<float32>(std::max(SamplesX, 2u) - 1u); }
    float32 Level0TexelZ() const { return LatticeExtentZ() / static_cast<float32>(std::max(SamplesZ, 2u) - 1u); }
};

/// True when a requester configured with `a` asks for the same pages as one configured with `b`: the
/// same pyramid at the same world position and height range.
bool SamePagePlacement(const PageRequestTerrain& a, const PageRequestTerrain& b);

/// The first pinned level of a pyramid of `faces` faces, level-0 texel `level0Texel` meters: 0 when
/// all its pages fit cacheSlots / kPinWholePyramidCacheFraction, else the coarsest levels that fit
/// with a texel of at least kPinnedPageTexelMeters, and at least the top level (planets 3.5).
uint32 FirstPinnedPageLevel(std::span<const PageStreaming::PageStoreLevel> levels, uint32 faces, float32 level0Texel,
                            uint32 cacheSlots);

/// One view a terrain's pages are requested for.
struct PageRequestCamera
{
    /// The eye in world meters; a planet's requester takes it relative to the planet's center.
    Mathematics::WorldPosition Position;
    Mathematics::Vector3 Forward;      ///< the view direction, unit length when HasDirection
    float32 HorizontalHalfFov = 0.0f;  ///< radians, half the horizontal field of view
    bool HasDirection = false;         ///< false: the view looks every way (a bake, a probe)
};

/// True when `a` and `b` ask a requester for the same pages: every member equal.
bool SamePageCamera(const PageRequestCamera& a, const PageRequestCamera& b);

/// Where on a terrain a requester refines: the whole disc around each camera (the geometry, which
/// casts shadows and collides behind the camera), or the view wedge (the shading fields).
enum class PageRequestArea : uint8
{
    Disc,
    /// The pages whose footprint meets some camera's horizontal field plus kPageWedgeMarginRadians,
    /// or lies within kPageWedgeFootPages page widths of some camera's foot (planets design 3.5), or
    /// any page when some camera has no direction.
    Wedge,
};

/// The angle the wedge adds to each side of a camera's horizontal field: 15 degrees.
inline constexpr float32 kPageWedgeMarginRadians = 0.2617994f;
/// The page widths around a camera's foot that the wedge refines in every direction.
inline constexpr float32 kPageWedgeFootPages = 2.0f;

/// The pages a terrain's field needs for its cameras, each frame. Holds the terrain's pyramid and
/// its scratch, so a frame allocates nothing once the request set's size has been seen.
class PageRequester
{
public:
    /// (Re)configure for `terrain`: its pyramid and pinned levels, refined over `area`.
    void Configure(const PageRequestTerrain& terrain, PageRequestArea area);
    /// Every page of the pinned levels, then each child whose footprint box's nearest point needs the
    /// child's level for a camera whose area holds it; the set is closed under parents. Returns false,
    /// `out` untouched, when the cameras and the view equal the last Build's since Configure.
    bool Build(std::span<const PageRequestCamera> cameras, const PageLevelView& view,
               std::vector<PageStreaming::PageWant>& out);

    uint32 FirstPinnedLevel() const { return m_FirstPinned; }

private:
    // The world rectangle of a page's footprint.
    struct Footprint
    {
        float32 MinX = 0.0f;
        float32 MinZ = 0.0f;
        float32 MaxX = 0.0f;
        float32 MaxZ = 0.0f;
    };
    // A camera as the wedge test reads it, prepared once per Build.
    struct WedgeView
    {
        Mathematics::WorldPosition Position;
        float32 ForwardX = 0.0f; // the horizontal forward, unit length
        float32 ForwardZ = 0.0f;
        float32 CosReach = -1.0f; // the cosine of the half field plus kPageWedgeMarginRadians
        bool EveryBearing = true;
    };
    // A page on the walk's frontier and its distance over the requester's area.
    struct FrontierPage
    {
        PageStreaming::PageAddress Address;
        float32 Distance = 0.0f;
    };

    static Footprint FootprintOf(const PageRequestTerrain& terrain, const PageStreaming::PageAddress& address);
    // The rectangle of `box` relative to `camera`, in meters.
    static Footprint FootprintFrom(const Footprint& box, const Mathematics::WorldPosition& camera);
    // Distance from `camera` to the box of a page's footprint: its rectangle and the field's height range.
    static float32 DistanceToFootprint(const PageRequestTerrain& terrain, const Footprint& box,
                                       const Mathematics::WorldPosition& camera);
    // True when `box` meets the wedge of `view` (PageRequestArea::Wedge).
    static bool InWedge(const Footprint& box, const WedgeView& view);
    void PrepareViews(std::span<const PageRequestCamera> cameras);
    // The nearest distance to a page's footprint box from the views whose `area` holds it; the
    // largest float when none does.
    float32 NearestDistance(const PageStreaming::PageAddress& address, PageRequestArea area) const;

    PageRequestTerrain m_Terrain;
    std::vector<PageStreaming::PageStoreLevel> m_Levels;
    std::vector<WedgeView> m_Views;
    std::vector<FrontierPage> m_Frontier;
    std::vector<PageRequestCamera> m_BuiltCameras; // the last Build's inputs
    PageLevelView m_BuiltView;
    bool m_Built = false;
    uint32 m_FirstPinned = 0;
    PageRequestArea m_Area = PageRequestArea::Disc;
};

} // namespace GameEngine::TerrainECS
