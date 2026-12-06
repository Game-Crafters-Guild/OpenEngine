#include "SceneView/SceneViewCameraPoseForms.h"

#include <nlohmann/json.hpp>

#include <cmath>

namespace GameEngine::Editor
{
namespace
{

// The angle `t` of the way from `from` to `to` along the shorter arc, in degrees.
float InterpolateAngleDeg(float from, float to, float t)
{
    // std::fmod keeps the sign of the dividend, so the delta is moved into [-180, 180] by hand.
    float delta = std::fmod(to - from, 360.0f);
    if (delta < -180.0f)
        delta += 360.0f;
    else if (delta > 180.0f)
        delta -= 360.0f;
    return from + delta * t;
}

} // namespace

SceneViewCameraPose InterpolateCameraPose(const SceneViewCameraPose& from, const SceneViewCameraPose& to, float t)
{
    SceneViewCameraPose pose = from;
    // A double lerp per axis: it ends exactly on `to` at t = 1.
    const double progress = t;
    pose.Position = Mathematics::WorldPosition{std::lerp(from.Position.X, to.Position.X, progress),
                                               std::lerp(from.Position.Y, to.Position.Y, progress),
                                               std::lerp(from.Position.Z, to.Position.Z, progress)};
    pose.Distance = std::lerp(from.Distance, to.Distance, t);
    pose.YawDeg = InterpolateAngleDeg(from.YawDeg, to.YawDeg, t);
    pose.PitchDeg = InterpolateAngleDeg(from.PitchDeg, to.PitchDeg, t);
    return pose;
}

nlohmann::json CameraPoseToBookmarkJson(const SceneViewCameraPose& pose)
{
    return {{"pos", {pose.Position.X, pose.Position.Y, pose.Position.Z}},
            {"yawDeg", pose.YawDeg},
            {"pitchDeg", pose.PitchDeg},
            {"distance", pose.Distance},
            {"is2D", pose.Is2D}};
}

void ReadBookmarkCameraPose(const nlohmann::json& json, SceneViewCameraPose& pose)
{
    if (json.contains("pos") && json["pos"].is_array() && json["pos"].size() == 3 && json["pos"][0].is_number() &&
        json["pos"][1].is_number() && json["pos"][2].is_number())
    {
        pose.Position = Mathematics::WorldPosition{json["pos"][0].get<double>(), json["pos"][1].get<double>(),
                                                   json["pos"][2].get<double>()};
    }
    if (json.contains("yawDeg") && json["yawDeg"].is_number())
        pose.YawDeg = json["yawDeg"].get<float>();
    if (json.contains("pitchDeg") && json["pitchDeg"].is_number())
        pose.PitchDeg = json["pitchDeg"].get<float>();
    if (json.contains("distance") && json["distance"].is_number())
        pose.Distance = json["distance"].get<float>();
    if (json.contains("is2D") && json["is2D"].is_boolean())
        pose.Is2D = json["is2D"].get<bool>();
}

} // namespace GameEngine::Editor
