#include "Markups/MarkupPathPort.h"

#include "Components/Markup/Markup.h"
#include "Components/Spline/SplineComponent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "MarkupECS/MarkupRegionArea.h"
#include "MarkupECS/MarkupRegionMesh.h"
#include "Markups/MarkupRegion/MarkupRegionDisplay.h"
#include "Markups/MarkupRegion/MarkupRegionPort.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "SplineECS/SplineService.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace GameEngine::Editor
{

using Mathematics::Vector3;
using nlohmann::json;

namespace
{

// Consecutive points closer than this are one point.
constexpr float32 kMinPathSpacing = 0.01f;

const Spline::SplineData* PathSplineData(const ECS::World& world, ECS::EntityHandle path)
{
    const auto* spline = world.GetComponent<Components::SplineComponent>(path);
    const SplineECS::SplineService* service = SplineECS::SplineService::TryGet();
    if (!spline || !service)
        return nullptr;
    return service->GetSplineData(SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
}

// The type as the port names it: "smooth" for the Catmull-Rom curve markup_create's smooth makes;
// a type the spline inspector set otherwise reads as it.
const char* PathTypeName(Spline::SplineType type)
{
    switch (type)
    {
    case Spline::SplineType::Linear:
        return "linear";
    case Spline::SplineType::CatmullRom:
        return "smooth";
    case Spline::SplineType::CubicBezier:
        return "bezier";
    }
    return "linear";
}

} // namespace

bool IsMarkupPath(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.GetComponent<Components::Markup>(entity) &&
           world.GetComponent<Components::SplineComponent>(entity) &&
           !world.GetComponent<Components::MarkupRegion>(entity);
}

std::optional<std::string> ReadPathPoints(const json& value, std::vector<Mathematics::WorldPosition>& out)
{
    out.clear();
    if (!value.is_array() || value.size() < kMinPathPoints || value.size() > kMaxPathPoints)
        return std::string("points must be 2 to 256 [x, y, z] points in meters, in order along the way");
    for (const json& point : value)
    {
        if (!point.is_array() || point.size() != 3 ||
            !std::all_of(point.begin(), point.end(), [](const json& part) { return part.is_number(); }))
            return std::string("Each point is [x, y, z] in meters");
        const Mathematics::WorldPosition read{point[0].get<float64>(), point[1].get<float64>(), point[2].get<float64>()};
        if (!std::isfinite(read.X) || !std::isfinite(read.Y) || !std::isfinite(read.Z))
            return std::string("The points must be finite numbers");
        if (!out.empty() && (read - out.back()).Length() < kMinPathSpacing)
            return "Points " + std::to_string(out.size() - 1) + " and " + std::to_string(out.size()) +
                   " are the same place; drop one";
        out.push_back(read);
    }
    return std::nullopt;
}

void StandPathOnGround(ECS::World& world, std::span<Mathematics::WorldPosition> points)
{
    for (Mathematics::WorldPosition& point : points)
    {
        if (const std::optional<float32> ground = MarkupTerrainHeightAt(world, point))
            point.Y = *ground;
    }
}

Components::Transform NewPathPlacement(std::span<const Mathematics::WorldPosition> points)
{
    return Components::Transform::FromTRS(points.front(), Mathematics::Quaternion::Identity(), Vector3(1.0f, 1.0f, 1.0f));
}

void AddPathParts(ECS::World& world, ECS::EntityHandle entity, const Components::WorldTransform& placement,
                  std::span<const Mathematics::WorldPosition> points, Spline::SplineType type)
{
    SplineECS::SplineService& splines = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle handle = splines.CreateSpline(type, false);
    Spline::SplineData& data = *splines.GetSplineData(handle);
    // Each point's offset from the placement is taken in double and rounded once.
    const Mathematics::Matrix4x4 worldToLocal = Mathematics::Inverse(placement.ToMatrix4x4(Vector3(0.0f, 0.0f, 0.0f)));
    for (const Mathematics::WorldPosition& point : points)
        data.AddPoint(worldToLocal.TransformPoint(point - placement.GetPosition()), 0.0f);
    data.MarkDirty();
    Spline::RebuildSplineCache(data);
    Components::SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    spline.DefaultRadius = 0.0f; // a path mark-up has no swept band
    Components::WorldTransform placed{};
    placed.Position = placement.Position;
    placed.Basis = placement.Basis;
    world.AddComponentImmediate(entity, placed);
    world.AddComponentImmediate(entity, spline);
}

PathKnots PathFrameKnots(const ECS::World& world, ECS::EntityHandle path)
{
    PathKnots knots;
    const Spline::SplineData* data = PathSplineData(world, path);
    if (!data)
        return knots;
    const Components::WorldTransform::Frame placement = MarkupPlacementFrame(world, path);
    knots.Anchor = placement.Anchor;
    knots.Points.reserve(data->Points.size());
    for (const Spline::SplineControlPoint& point : data->Points)
        knots.Points.push_back(placement.Matrix.TransformPoint(point.Position));
    return knots;
}

json PathShapeJson(const ECS::World& world, ECS::EntityHandle path, std::span<const Vector3> drapedLine)
{
    json points = json::array();
    const PathKnots knots = PathFrameKnots(world, path);
    for (const Vector3& point : knots.Points)
    {
        const Mathematics::WorldPosition placed = knots.Anchor + point;
        points.push_back(json::array({placed.X, placed.Y, placed.Z}));
    }
    const Spline::SplineData* data = PathSplineData(world, path);
    const std::span<const Vector3> line = drapedLine.empty() ? std::span<const Vector3>(knots.Points) : drapedLine;
    return json{{"shape", "path"},
                {"points", std::move(points)},
                {"type", data ? PathTypeName(data->Type) : "linear"},
                {"length", MarkupECS::PolylineLength(line)}};
}

} // namespace GameEngine::Editor
