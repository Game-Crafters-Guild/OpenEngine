#include "DebugServer/GroundQueryDebugHandlers.h"

#include "Core/Engine.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "ECS/World.h"
#include "Serialization/JsonMath.h"
#include "Engine/Rendering/WindField.h"

#include <algorithm>
#include <string>

#include <nlohmann/json.hpp>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

// One request reads a few probes, not a field: a cap keeps a typo from sampling a million points on the
// main thread.
constexpr std::size_t kMaxWindSamples = 4096u;

bool IsWorldPoint(const json& point)
{
    return point.is_array() && point.size() == 3u &&
           std::ranges::all_of(point, [](const json& value) { return value.is_number(); });
}

// The wind the query was built from, so a reading names the wind that answered it.
json DescribeSettings(const Wind::WindQuery& query)
{
    const Wind::WindSettings& settings = query.Settings();
    json layers = json::array();
    for (uint32 index = 0; index < settings.LayerCount; ++index)
    {
        const Wind::WindLayer& layer = settings.Layers[index];
        layers.push_back(json{{"heightMeters", layer.HeightMeters},
                              {"blowsTowardDegrees", layer.BlowsTowardDegrees},
                              {"speed", layer.SpeedMetersPerSecond}});
    }
    return json{{"frame", query.Frame().IsPlanet() ? "planet" : "flat"},
                {"blowsTowardDegrees", settings.BlowsTowardDegrees},
                {"speed", settings.SpeedMetersPerSecond},
                {"gustiness", settings.Gustiness},
                {"gustSizeMeters", settings.GustSizeMeters},
                {"gustSeed", settings.GustSeed},
                {"layers", std::move(layers)}};
}

json SampleWind(const EditorDebugServer::RequestContext& request)
{
    if (!request.params.contains("points") || !request.params["points"].is_array())
        return Editor::RefuseRequest("Missing points parameter: expected [[x, y, z], ...] in world meters");
    const json& points = request.params["points"];
    if (points.size() > kMaxWindSamples)
        return Editor::RefuseRequest("Too many points: " + std::to_string(points.size()) + " exceeds the " +
                                     std::to_string(kMaxWindSamples) + " sample cap");
    if (!std::ranges::all_of(points, IsWorldPoint))
        return Editor::RefuseRequest("Each point must be [x, y, z] in world meters");

    const ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    if (!world)
        return Editor::RefuseRequest("No world available");

    const auto query = Engine::Renderer::WindField::Read(*world);
    json samples = json::array();
    for (const json& point : points)
    {
        const Mathematics::WorldPosition position{point[0].get<double>(), point[1].get<double>(),
                                                  point[2].get<double>()};
        const Wind::WindSample mean = query.SampleMean(position);
        const Mathematics::Vector3 now = query.SampleNow(position);
        const Mathematics::Vector3F64 globalTravel = query.SampleGlobalTravel(position);
        samples.push_back(json{{"point", json::array({position.X, position.Y, position.Z})},
                               {"mean", Serialization::ToJson(mean.Velocity)},
                               {"meanSpeed", mean.Velocity.Length()},
                               {"gustiness", mean.Gustiness},
                               {"now", Serialization::ToJson(now)},
                               {"nowSpeed", now.Length()},
                               {"globalTravel", json::array({globalTravel.X, globalTravel.Y, globalTravel.Z})}});
    }
    return json{{"wind", DescribeSettings(query.Profile())}, {"samples", std::move(samples)}};
}

} // namespace

void RegisterWindDebugHandlers(EditorDebugServer& server)
{
    // What a script's Wind.SampleNow and Wind.SampleMean return at each point, from the query of the
    // frame: the steady wind, the gustiness and the wind now, in meters per second in world axes.
    server.RegisterHandler("sample_wind", SampleWind);
}

} // namespace GameEngine
