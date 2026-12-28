#pragma once

#include <cstdint>
#include <string_view>

namespace GameEngine::Engine::Renderer
{
// Quality presets trade sweep resolution and slice directions while keeping the
// radial tap count fixed across tiers.
enum class GtaoQuality : uint32_t
{
    Low,
    Medium,
    High,
    Ultra
};

// Radial taps per slice direction, shared by every preset. The sweep marks the
// sectors its taps land in, so its horizon is a maximum over samples and the
// occlusion it reports RISES with the tap count without converging: three,
// four and six taps differ by up to 84 % of the occlusion on the same frame.
// The tap count is therefore an accuracy setting for the estimator, not a noise
// setting, and cannot be a preset dial - a preset that raised it would change
// how dark the frame is and silently retune every AmbientOcclusion volume.
// Presets buy resolution and slice directions, both measured neutral in amount.
constexpr uint32_t kGtaoSweepSteps = 3;

struct GtaoQualitySettings
{
    uint32_t ResolutionDivisor;
    uint32_t Directions;
    uint32_t MaxDepthMip;
};

constexpr GtaoQualitySettings GetGtaoQualitySettings(GtaoQuality quality)
{
    switch (quality)
    {
    case GtaoQuality::Low:
        return {4, 5, 5};
    case GtaoQuality::Medium:
        return {2, 5, 5};
    case GtaoQuality::High:
        return {1, 5, 5};
    case GtaoQuality::Ultra:
        return {1, 8, 5};
    }
    return {2, 5, 5};
}

inline bool ParseGtaoQuality(std::string_view name, GtaoQuality& out)
{
    if (name == "low")
        out = GtaoQuality::Low;
    else if (name == "medium")
        out = GtaoQuality::Medium;
    else if (name == "high")
        out = GtaoQuality::High;
    else if (name == "ultra")
        out = GtaoQuality::Ultra;
    else
        return false;
    return true;
}

/// The most a view may spend on ambient occlusion. Low and Medium are the qualities of the same name. High is no
/// limit, so an Ultra of the render graph stays. Off leaves the occlusion inactive.
enum class AmbientOcclusionLimit : uint8_t
{
    Off = 0,
    Low = 1,
    Medium = 2,
    High = 3,
};

/// The quality to draw `authored` with under `limit`. It never raises a quality. Off returns `authored`; the caller
/// keeps the node inactive.
constexpr GtaoQuality LimitGtaoQuality(GtaoQuality authored, AmbientOcclusionLimit limit)
{
    if (limit == AmbientOcclusionLimit::Low)
        return GtaoQuality::Low;
    if (limit == AmbientOcclusionLimit::Medium && authored > GtaoQuality::Medium)
        return GtaoQuality::Medium;
    return authored;
}
} // namespace GameEngine::Engine::Renderer
