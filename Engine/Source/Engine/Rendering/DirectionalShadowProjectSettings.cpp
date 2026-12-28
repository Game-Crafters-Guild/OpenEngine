#include "Engine/Rendering/DirectionalShadowProjectSettings.h"

#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Logger/Logger.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace GameEngine::Rendering
{
namespace
{
uint32 Distance(uint32 a, uint32 b)
{
    return a > b ? a - b : b - a;
}

uint32 ClampToUint32(uint64_t value)
{
    return static_cast<uint32>(std::min<uint64_t>(value, std::numeric_limits<uint32>::max()));
}

// A whole number written as a number or as a string of digits; a negative one reads as 0. Anything else gives no
// size.
std::optional<uint32> ReadRequestedResolution(const nlohmann::json& value)
{
    if (value.is_number_unsigned())
        return ClampToUint32(value.get<uint64_t>());
    if (value.is_number_integer())
        return ClampToUint32(static_cast<uint64_t>(std::max<int64_t>(0, value.get<int64_t>())));
    if (!value.is_string())
        return std::nullopt;
    const std::optional<uint64_t> parsed = ParseUnsigned(value.get_ref<const std::string&>());
    if (!parsed)
        return std::nullopt;
    return ClampToUint32(*parsed);
}

// One warning for a stored value that the reader does not use as written. Silent for an empty `sourceFile`.
void WarnUnusableValue(const std::filesystem::path& sourceFile, const char* key, const nlohmann::json& value,
                       std::string_view expected, std::string_view used, std::string_view settingRow)
{
    if (sourceFile.empty())
        return;
    Logger::Log::Warning(
        "Project settings: rendering.{} is {} in '{}', {}, so the sun's shadow map uses {}. Set {} in {}.", key,
        value.dump(), PathToUtf8(sourceFile), expected, used, settingRow,
        DirectionalShadowProjectSettings::kSettingsPath);
}

constexpr std::string_view kResolutionExpected = "not one of 1024, 2048, 4096 or 8192";
static_assert(DirectionalShadowProjectSettings::kResolutionSteps ==
                  std::array<uint32, 4>{1024, 2048, 4096, 8192},
              "kResolutionExpected names the steps");
} // namespace

DirectionalShadowSizeSource DirectionalShadowProjectSettings::SizeSource() const
{
    if (Resolution.has_value())
        return DirectionalShadowSizeSource::ProjectSetting;
    return ResolutionUnreadable ? DirectionalShadowSizeSource::UnreadableValue : DirectionalShadowSizeSource::Default;
}

uint32 DirectionalShadowProjectSettings::NearestResolutionStep(uint32 requested)
{
    uint32 nearest = kResolutionSteps.front();
    for (const uint32 step : kResolutionSteps)
        if (Distance(requested, step) < Distance(requested, nearest))
            nearest = step;
    return nearest;
}

DirectionalShadowProjectSettings DirectionalShadowProjectSettings::ReadFrom(const nlohmann::json& rendering,
                                                                            const std::filesystem::path& sourceFile)
{
    DirectionalShadowProjectSettings settings{};
    if (!rendering.is_object())
        return settings;

    if (const auto it = rendering.find(kResolutionKey); it != rendering.end())
    {
        if (const std::optional<uint32> requested = ReadRequestedResolution(*it))
        {
            settings.Resolution = NearestResolutionStep(*requested);
            if (*settings.Resolution != *requested)
                WarnUnusableValue(sourceFile, kResolutionKey, *it, kResolutionExpected,
                                  std::to_string(*settings.Resolution), "Shadow Resolution");
        }
        else
        {
            settings.ResolutionUnreadable = true;
            WarnUnusableValue(sourceFile, kResolutionKey, *it, kResolutionExpected, std::to_string(kDefaultResolution),
                              "Shadow Resolution");
        }
    }

    if (const auto it = rendering.find(kProjectionKey); it != rendering.end())
    {
        const bool close = it->is_string() && it->get_ref<const std::string&>() == kCloseProjectionToken;
        settings.StableProjection = it->is_string() && it->get_ref<const std::string&>() == kStableProjectionToken;
        if (!close && !settings.StableProjection)
            WarnUnusableValue(sourceFile, kProjectionKey, *it, "not \"close\" or \"stable\"", "the Close projection",
                              "Stable Projection");
    }
    return settings;
}

void DirectionalShadowProjectSettings::WriteTo(nlohmann::json& rendering) const
{
    if (Resolution.has_value())
        rendering[kResolutionKey] = *Resolution;
    else if (rendering.is_object())
        rendering.erase(kResolutionKey);
    rendering[kProjectionKey] = StableProjection ? kStableProjectionToken : kCloseProjectionToken;
}

void DirectionalShadowProjectSettings::ApplyTo(Engine::Renderer::RenderServices& renderServices) const
{
    renderServices.EnsureFeature<Engine::Renderer::ShadowMapRenderFeature>().ApplyProjectSettings(*this);
}

} // namespace GameEngine::Rendering
