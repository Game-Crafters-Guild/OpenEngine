#include "DebugServer/GroundQueryDebugHandlers.h"

#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "DebugServer/Terrain/TerrainStatsReport.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "SplineRecipes/PlacementGroundGap.h"
#include "TerrainECS/SurfaceHeightQuery.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

// One request samples a route, not a scene: a few thousand stations is the whole
// of a long approach road at 0.5 m spacing, and the cap keeps a typo from asking
// the editor to bilinear-sample a million points on the main thread.
constexpr std::size_t kMaxGroundSamples = 8192u;

// A request fetches at most this many finest height pages on the main thread. Each fetch reads one
// page from the cooked height store on disk and decodes it, or evaluates it for a generated terrain.
constexpr uint32 kMaxFinestPageFetches = 64u;

// A piece with no gap numbers says which cause left it that way, because the
// fixes differ: wait out a streaming tile, move a piece off the terrain edge,
// and stop asking a wall how far above the ground its underside floats.
const char* DescribeGapStatus(SplineRecipes::GroundGapStatus status)
{
    switch (status)
    {
    case SplineRecipes::GroundGapStatus::Measured:
        return "measured";
    case SplineRecipes::GroundGapStatus::NoGroundSampled:
        return "noGroundSampled";
    case SplineRecipes::GroundGapStatus::UndersideNearVertical:
        return "undersideNearVertical";
    case SplineRecipes::GroundGapStatus::DegenerateFootprint:
        return "degenerateFootprint";
    }
    return "unknown";
}

// "No terrain here" is an answer, not a failure: the surface is absent before
// provisioning and in an empty scene, and a caller that cannot tell those from a
// malformed request will read zero as ground.
json UnresolvedSurface()
{
    return json{{"resolved", false},
                {"note", "no enabled terrain with height data at the first point: an unprovisioned "
                         "terrain, a planet that does not stream its pages yet, or an empty scene"}};
}

// A point of the request: [x, z] (y 0) or [x, y, z].
bool IsGroundPoint(const json& point)
{
    return point.is_array() && (point.size() == 2u || point.size() == 3u) &&
           std::ranges::all_of(point, [](const json& value) { return value.is_number(); });
}

Mathematics::WorldPosition GroundPointOf(const json& point)
{
    if (point.size() == 2u)
        return Mathematics::WorldPosition{point[0].get<float64>(), 0.0, point[1].get<float64>()};
    return Mathematics::WorldPosition{point[0].get<float64>(), point[1].get<float64>(), point[2].get<float64>()};
}

json DescribePlanetSurface(const TerrainECS::SurfaceHeightQuery& query)
{
    const TerrainECS::SurfaceHeightSphere& sphere = query.Sphere();
    return json{{"kind", "planet"},
                {"center", {sphere.Center.X, sphere.Center.Y, sphere.Center.Z}},
                {"referenceRadius", sphere.ReferenceRadius},
                {"faceSamples", sphere.FaceSamples}};
}

// Each point's height above the reference radius on the line from the center through it, and the
// surface point there. Unsampled when no page under it is on the CPU, or at the center.
json SamplePlanetGround(const TerrainECS::SurfaceHeightQuery& query, const json& points)
{
    const TerrainECS::SurfaceHeightSphere& sphere = query.Sphere();
    json samples = json::array();
    for (const json& point : points)
    {
        const Mathematics::WorldPosition position = GroundPointOf(point);
        TerrainECS::SurfaceHeightSample height;
        const bool sampled =
            query.SampleHeight(position, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, height);
        json sample{{"x", position.X}, {"y", position.Y}, {"z", position.Z}, {"sampled", sampled}};
        if (sampled)
        {
            const Mathematics::WorldPosition surface =
                sphere.Center + position.ExactOffsetFrom(sphere.Center).Normalize() *
                                    (sphere.ReferenceRadius + static_cast<float64>(height.Height));
            sample["height"] = height.Height;
            sample["surface"] = {surface.X, surface.Y, surface.Z};
            sample["level"] = height.Level;
            sample["finest"] = height.Detail == TerrainECS::SurfaceHeightDetail::Finest;
        }
        samples.push_back(std::move(sample));
    }
    return samples;
}

} // namespace

void RegisterGroundQueryDebugHandlers(EditorDebugServer& server)
{
    // The composed ground the renderer and the conform placement actually stand
    // on: the CPU heightfield AFTER the modifier stack — flattens, corridors,
    // stamps and noise — not the base heightmap an offline model reads. That
    // difference is the whole point of the method: a scene-authored corridor
    // exists only here.
    //
    // Terrain only, by construction. This reads the heightfield directly rather
    // than tracing the scene, so it never reports a mesh, a prop or a bridge
    // deck as ground; a caller that wants "what would I land on" wants a conform
    // ray instead.
    server.RegisterHandler("sample_ground_height",
                           [](const EditorDebugServer::RequestContext& ctx) -> json
    {
        if (!ctx.params.contains("points") || !ctx.params["points"].is_array())
            return Editor::RefuseRequest("Missing points parameter — expected [[x, z], ...] or, on a planet, "
                                         "[[x, y, z], ...]");

        const auto& points = ctx.params["points"];
        if (points.size() > kMaxGroundSamples)
            return Editor::RefuseRequest("Too many points: " + std::to_string(points.size()) +
                                             " exceeds the " + std::to_string(kMaxGroundSamples) +
                                             " sample cap");

        // The whole request is validated BEFORE any scene state is read, so
        // "malformed" and "no surface here" cannot swap places with the scene: a
        // shape check inside the sampling loop answers [[1, 2, 3]] with the
        // terrain's absence in an empty scene and with the real complaint in a
        // terrain scene, which is the one thing a caller cannot debug.
        for (const auto& point : points)
        {
            if (!IsGroundPoint(point) || point.size() != points[0].size())
                return Editor::RefuseRequest("Each point must be [x, z] or [x, y, z], every point the same");
        }

        auto* world = EngineCore::GetInstance().GetPrimaryWorld();
        if (!world)
            return Editor::RefuseRequest("No world available");

        // The terrain under the first point answers every point.
        const Mathematics::WorldPosition first = points.empty() ? Mathematics::WorldPosition{} : GroundPointOf(points[0]);
        const TerrainECS::SurfaceHeightQuery query = TerrainECS::ResolveSurfaceHeightQuery(*world, first);
        if (query.IsSpherical())
        {
            if (!points.empty() && points[0].size() != 3u)
                return Editor::RefuseRequest("On a planet each point must be [x, y, z]: the height is read on "
                                             "the line from the planet's center through the point");
            return json{{"resolved", true},
                        {"surface", DescribePlanetSurface(query)},
                        {"samples", SamplePlanetGround(query, points)}};
        }
        if (!query.IsValid())
            return UnresolvedSurface();

        json samples = json::array();
        uint32 fetches = 0;
        uint32 coarsePastCap = 0;
        uint32 coarseNoFinestPage = 0;
        for (const auto& point : points)
        {
            const Mathematics::WorldPosition position = GroundPointOf(point);
            const bool pastCap = fetches == kMaxFinestPageFetches;

            // Outside the footprint there is no ground and never will be;
            // inside it but unsampled means no page is on the CPU there yet.
            // Collapsing those into one "false" is how a caller ends up bedding
            // geometry into a streaming hole, so they stay separate. A coarse
            // answer is reported with its level and `finest` false.
            const bool inside = query.ContainsXZ(position);
            const Mathematics::WorldPosition ground{position.X, 0.0, position.Z};
            TerrainECS::SurfaceHeightSample height;
            bool sampled = false;
            if (pastCap)
                sampled = query.SampleHeight(ground, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, height);
            else
            {
                const TerrainECS::FinestSurfaceHeightRead read =
                    TerrainECS::SampleFinestSurfaceHeight(*world, ground, query, height);
                sampled = read.Sampled;
                fetches += read.Fetched ? 1u : 0u;
            }

            json sample{{"x", position.X}, {"z", position.Z}, {"inside", inside}, {"sampled", sampled}};
            if (sampled)
            {
                const bool finest = height.Detail == TerrainECS::SurfaceHeightDetail::Finest;
                coarsePastCap += !finest && pastCap ? 1u : 0u;
                coarseNoFinestPage += !finest && !pastCap ? 1u : 0u;
                sample["y"] = height.Height;
                sample["level"] = height.Level;
                sample["finest"] = finest;
            }
            samples.push_back(std::move(sample));
        }

        json reply{{"resolved", true},
                   {"surface", Editor::DescribeGroundSurface(*world, first, query)},
                   {"samples", std::move(samples)}};
        if (coarsePastCap + coarseNoFinestPage > 0u)
            reply["note"] = std::to_string(coarsePastCap) + " samples answered from a coarser level after the request "
                            "used its " + std::to_string(kMaxFinestPageFetches) + " page fetches: ask again for "
                            "those points. " + std::to_string(coarseNoFinestPage) + " samples answered from a "
                            "coarser level because the height store gives no finest page there: asking again "
                            "gives the same answer until the store holds that page. Do not place on a sample with "
                            "finest false.";
        return reply;
    });

    // The signed ground-to-underside gap for every piece a spline route placed:
    // positive floating, negative buried. This is the quantity a conforming
    // placement actually fails on. Station tilt is not — flattening the ground
    // under a slab lowers its tilt and opens its gap at the same time, so tilt
    // improves as the defect worsens.
    server.RegisterHandler("get_placement_ground_gap",
                           [](const EditorDebugServer::RequestContext& ctx) -> json
    {
        // Validated before any state is read, for the reason the sampling handler
        // above states: a malformed request must not be answered with the scene's
        // condition.
        if (!ctx.params.contains("entityId"))
            return Editor::RefuseRequest("Missing entityId parameter — the spline route entity");
        ECS::EntityHandle route;
        std::string error;
        if (!Editor::ReadEntityJson(ctx.params["entityId"], "entityId", route, error))
            return Editor::RefuseRequest(error + " — the spline route entity");

        auto* world = EngineCore::GetInstance().GetPrimaryWorld();
        if (!world)
            return Editor::RefuseRequest("No world available");

        if (!world->IsValid(route))
            return Editor::RefuseRequest("Invalid entity");

        const auto* routeTransform = world->GetComponent<Components::WorldTransform>(route);
        const Mathematics::WorldPosition routePoint =
            routeTransform ? routeTransform->GetPosition() : Mathematics::WorldPosition{};
        const TerrainECS::SurfaceHeightQuery query = TerrainECS::ResolveSurfaceHeightQuery(*world, routePoint);
        if (!query.IsValid())
            return UnresolvedSurface();

        std::vector<SplineRecipes::PieceGroundGap> gaps;
        SplineRecipes::MeasureRouteGroundGaps(*world, route, query, gaps);

        json pieces = json::array();
        float32 worstFloating = std::numeric_limits<float32>::lowest();
        float32 worstBuried = std::numeric_limits<float32>::max();
        ECS::EntityHandle worstFloatingPiece;
        ECS::EntityHandle worstBuriedPiece;
        uint32 measured = 0u;
        for (const SplineRecipes::PieceGroundGap& gap : gaps)
        {
            json piece{
                {"entityId", Editor::EntityJson(gap.Piece)},
                {"status", DescribeGapStatus(gap.Status)},
                {"undersideCenterY", gap.UndersideCenterY},
                {"probesSampled", gap.ProbesSampled},
                {"probesRequested", gap.ProbesRequested},
                {"fullySampled", gap.FullySampled()}};

            // A display label, renumbered whenever spacing changes — readable,
            // never an identity. Match pieces by entityId.
            if (const auto* name = world->GetComponent<Components::Name>(gap.Piece))
                piece["name"] = std::string(name->View());

            // Per-probe detail is the point of probing five places: a summary
            // cannot say WHICH corner is buried, and on a tilted piece the answer
            // is not the one a box around it would nominate.
            if (gap.ProbesRequested > 0u)
            {
                json probes = json::array();
                for (const SplineRecipes::GroundGapProbe& probe : gap.Probes)
                {
                    json entry{{"x", probe.X},
                               {"z", probe.Z},
                               {"undersideY", probe.UndersideY},
                               {"sampled", probe.Sampled}};
                    if (probe.Sampled)
                    {
                        entry["groundY"] = probe.GroundY;
                        entry["gap"] = probe.Gap;
                    }
                    probes.push_back(std::move(entry));
                }
                piece["probes"] = std::move(probes);
            }

            if (gap.Status == SplineRecipes::GroundGapStatus::Measured)
            {
                piece["minGap"] = gap.MinGap;
                piece["maxGap"] = gap.MaxGap;
                piece["centerGap"] = gap.CenterGap;
                if (gap.MaxGap > worstFloating)
                {
                    worstFloating = gap.MaxGap;
                    worstFloatingPiece = gap.Piece;
                }
                if (gap.MinGap < worstBuried)
                {
                    worstBuried = gap.MinGap;
                    worstBuriedPiece = gap.Piece;
                }
                ++measured;
            }
            pieces.push_back(std::move(piece));
        }

        json summary{{"pieceCount", static_cast<uint32_t>(gaps.size())},
                     {"measuredCount", measured}};
        if (measured > 0u)
        {
            summary["worstFloating"] = worstFloating;
            summary["worstFloatingEntityId"] = Editor::EntityJson(worstFloatingPiece);
            summary["worstBuried"] = worstBuried;
            summary["worstBuriedEntityId"] = Editor::EntityJson(worstBuriedPiece);
        }

        return json{{"resolved", true},
                    {"surface", Editor::DescribeGroundSurface(*world, routePoint, query)},
                    {"summary", std::move(summary)},
                    {"pieces", std::move(pieces)}};
    });
}

} // namespace GameEngine
