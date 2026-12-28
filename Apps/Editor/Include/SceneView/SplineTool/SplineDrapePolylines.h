#pragma once

#include "Components/Spline/SplinePlacement.h"
#include "ECS/Entity.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Placement/TileLayout.h"
#include "Spline/SplineTypes.h"
#include "SplineRecipes/SplineSurfaceConform.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::ECS { class World; }
namespace GameEngine::Mathematics { struct Matrix4x4; }
namespace GameEngine::Spline { class SplineData; }

namespace GameEngine::Editor::SceneTools
{

// Draped display polylines for a spline: the centerline and, on request, the width edges, sampled along the arc,
// placed by `frameM`, then conformed to the scene through the shared ConformRayDown. Display and tile placement
// share this order, the ray, the conform-miss rule (HoldSurfaceAcrossGaps) and the scaling of length and width.
//
// The caller names the conform TARGET (SplineConformTarget). The spline drape
// gizmo reads no recipe and passes Scene, so over a prop its drawn line can sit
// on the prop while a TerrainOnly recipe's pieces stand on the terrain beneath
// it; a mark-up region passes TerrainOnly, so its walls stand on the ground
// under a house or a tree.
//
// Tiles additionally re-probe the surface under each station
// (TileLayout's per-station probe), so within one display step a sharp
// feature — a kerb, a berm — can still separate the drawn line from a tile:
// the line is a preview at display density, not the placement measurement.

// Drape sampling density along the world-space arc, and its safety cap.
// Deliberately coarser than placement's kCenterlineStepMetres: the budget
// here is per-frame display cost, not tile-station accuracy.
inline constexpr float kDrapeSampleStepMetres = 1.0f;
inline constexpr uint32_t kDrapeMaxSamples = 256;
// Ride slightly above the conform hit so the depth-tested centerline and
// envelope edges don't z-fight the ground: under the overlay's depth split,
// z-fighting scatters a line's pixels between the dimmed and full-strength
// passes and it shimmers. Constant world units: the drape tracks the surface,
// so a camera-scaled lift would detach the line from the ground it describes.
// It is NOT what keeps the width band visible over tiles — the band opts into
// the always-on-top pass instead of trying to out-climb them.
inline constexpr float kDrapeSurfaceLiftMetres = 0.15f;
inline constexpr float kDrapeMinHalfWidth = 0.01f;

struct SplineDrapedPolylines
{
    std::vector<Mathematics::Vector3> Center;
    std::vector<Mathematics::Vector3> Left;
    std::vector<Mathematics::Vector3> Right;
};

// The samples a SplineDrapeBuild takes along the centerline, and along each edge: one
// conform ray each. 0 for a spline that it leaves empty.
uint32_t SplineDrapeSampleCount(const Spline::SplineData& data, const Mathematics::Matrix4x4& frameM);

// The polylines of a build: the centerline, or the centerline and the two edges.
constexpr uint32_t SplineDrapeLineCount(bool wantEdges) { return wantEdges ? 3u : 1u; }

// One build of a spline's draped centerline and, with wantEdges, its two width edges, in meters from `anchor` and placed
// by `frameM`. Each sample casts one DrapeRayDown: the ends of each polyline first, then the middle, then the middles
// between those. So the polylines can be shown after any number of rays. The storage stays for the next Begin.
class SplineDrapeBuild
{
public:
    // Samples the run at its authored altitudes and casts no ray. An invalid spline gives no sample.
    void Begin(const Spline::SplineData& data,
               const Mathematics::WorldPosition& anchor,
               const Mathematics::Matrix4x4& frameM,
               bool wantEdges,
               Components::SplineConformTarget target);

    // Casts the next rays, at most `maxRays`, and returns how many it cast.
    uint32_t Cast(ECS::World& world, uint32_t maxRays);
    uint32_t RaysLeft() const;
    // What the rays cast since Begin found.
    const SplineRecipes::ConformMissTally& Tally() const { return m_Tally; }

    // Writes the polylines of the rays cast so far into `out`. A sample with no ray yet lies on the straight line
    // between the rays beside it. A miss holds the nearest measured altitude, and a polyline with no hit keeps its
    // authored altitudes.
    void Write(SplineDrapedPolylines& out);

private:
    // One polyline into `out`, from the first `rays` of m_Order.
    void WriteLine(const std::vector<CenterSample>& line, uint32_t rays, std::vector<Mathematics::Vector3>& out);

    std::vector<Spline::SplineFrame> m_Frames;
    // A sample holds its authored place until its ray is cast.
    std::vector<CenterSample> m_Center;
    std::vector<CenterSample> m_Left;
    std::vector<CenterSample> m_Right;
    Mathematics::WorldPosition m_Anchor{};
    Components::SplineConformTarget m_Target{};
    SplineRecipes::ConformMissTally m_Tally;
    // The samples of one polyline in the order of their rays. A ray of each polyline goes to one before the next.
    std::vector<uint32_t> m_Order;
    uint32_t m_RaysCast = 0;
    // Scratch of WriteLine.
    std::vector<CenterSample> m_Line;
    std::vector<uint8_t> m_IsCast;
};

// Each knot's height on the draped centerline `center` at the knot's arc distance, into `out`: the
// foot of the knot's stem, on the drawn line. Casts no ray. Empty when `center` has fewer than two points.
void BuildSplineDrapedKnotHeights(const Spline::SplineData& data,
                                  std::span<const Mathematics::Vector3> center,
                                  std::vector<float>& out);

// The conform ray under `framePoint`, a point in meters from `anchor`: true on a hit, with `outFrameY` the hit's
// height in meters from `anchor`. The ray casts in the frame of `anchor`, so its column does not round far out.
// It reads the loaded terrain heights and loads no height page (TerrainPickHeights::Loaded): the drape is a display.
bool DrapeRayDown(ECS::World& world,
                  const Mathematics::WorldPosition& anchor,
                  const Mathematics::Vector3& framePoint,
                  float& outFrameY,
                  SplineRecipes::ConformMissTally* tally,
                  Components::SplineConformTarget target);

} // namespace GameEngine::Editor::SceneTools
