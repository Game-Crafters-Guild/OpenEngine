#pragma once

#include <nlohmann/json_fwd.hpp>
#include <string>

namespace GameEngine::Animation
{

struct Timeline;

/// Reads a .timeline document without a throw. A refused document returns false, `outError` names the
/// track, the field and the values it takes, and `outTimeline` stays unchanged.
bool LoadTimelineFromJson(const nlohmann::json& doc, Timeline& outTimeline, std::string* outError = nullptr);

/// The .timeline document of `timeline`, in the form LoadTimelineFromJson reads.
nlohmann::json SaveTimelineToJson(const Timeline& timeline);

} // namespace GameEngine::Animation
