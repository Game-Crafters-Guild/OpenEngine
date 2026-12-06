#include "Engine/Rendering/CascadeCacheLogFormat.h"

#include "Types/StringUtils.h"

#include <cassert>
#include <format>
#include <iterator>
#include <vector>

namespace GameEngine
{
namespace Engine::Renderer
{

const char* CascadeCacheDirtyCauseName(CascadeCacheDirtyCause cause)
{
    switch (cause)
    {
    case CascadeCacheDirtyCause::Cached: return "cached";
    case CascadeCacheDirtyCause::FirstRender: return "first";
    case CascadeCacheDirtyCause::ContributorPresent: return "contrib";
    case CascadeCacheDirtyCause::ExecUnderDraw: return "underdraw";
    case CascadeCacheDirtyCause::ContributorChanged: return "contribchg";
    case CascadeCacheDirtyCause::PhysicalChanged: return "phys";
    case CascadeCacheDirtyCause::CasterContentChanged: return "casters";
    case CascadeCacheDirtyCause::CameraChanged: return "camera";
    case CascadeCacheDirtyCause::CascadeFitChanged: return "fit";
    case CascadeCacheDirtyCause::ConfigChanged: return "config";
    case CascadeCacheDirtyCause::CullNotSettled: return "settle";
    case CascadeCacheDirtyCause::CasterDeformed: return "deformed";
    case CascadeCacheDirtyCause::CauseCount: break;
    }
    return "?";
}

const char* StaticCasterLayerModeName(StaticCasterLayerMode mode)
{
    switch (mode)
    {
    case StaticCasterLayerMode::Full: return "full";
    case StaticCasterLayerMode::Capture: return "capture";
    case StaticCasterLayerMode::Restore: return "restore";
    case StaticCasterLayerMode::ModeCount: break;
    }
    return "?";
}

std::string FormatCascadeCacheCauseHistogram(const CascadeShadowCache::StatsWindow& windows,
                                             uint64_t casterContentVersion)
{
    const CascadeShadowCache::Stats& window = windows.View;
    // The miss causes in Evaluate's order. Cached is a hit.
    constexpr CascadeCacheDirtyCause kMissCauses[] = {
        CascadeCacheDirtyCause::FirstRender,        CascadeCacheDirtyCause::ContributorPresent,
        CascadeCacheDirtyCause::ContributorChanged, CascadeCacheDirtyCause::ExecUnderDraw,
        CascadeCacheDirtyCause::PhysicalChanged,    CascadeCacheDirtyCause::CasterContentChanged,
        CascadeCacheDirtyCause::CameraChanged,      CascadeCacheDirtyCause::CascadeFitChanged,
        CascadeCacheDirtyCause::ConfigChanged,      CascadeCacheDirtyCause::CullNotSettled,
        CascadeCacheDirtyCause::CasterDeformed};
    // The kept static layers' modes in the order the line prints them.
    constexpr StaticCasterLayerMode kKeptModes[] = {StaticCasterLayerMode::Restore, StaticCasterLayerMode::Capture,
                                                    StaticCasterLayerMode::Full};
    std::vector<std::string> parts;
    parts.reserve(std::size(kMissCauses) + 1 + windows.Cascades.size() * (1 + std::size(kKeptModes)));
    for (const CascadeCacheDirtyCause cause : kMissCauses)
    {
        const char* name = CascadeCacheDirtyCauseName(cause);
        const uint64_t count = window.CauseCounts[static_cast<size_t>(cause)];
        parts.push_back(cause == CascadeCacheDirtyCause::CasterContentChanged
                            ? std::format("{} {}@v{}", name, count, casterContentVersion)
                            : std::format("{} {}", name, count));
    }
    parts.push_back("| kept");
    for (size_t cascade = 0; cascade < windows.Cascades.size(); ++cascade)
    {
        const CascadeShadowCache::Stats& cascadeWindow = windows.Cascades[cascade];
        if (cascadeWindow.Evaluated == 0)
            continue;
        parts.push_back(std::format("c{}", cascade));
        for (const StaticCasterLayerMode mode : kKeptModes)
            parts.push_back(std::format("{} {}", StaticCasterLayerModeName(mode),
                                        cascadeWindow.StaticModeCounts[static_cast<size_t>(mode)]));
    }
    return Join(parts, " ");
}

std::string FormatCascadeCacheCauseHistogramForCascade(const CascadeShadowCache::StatsWindow& windows,
                                                       uint32_t cascade, uint64_t casterContentVersion)
{
    assert(cascade < windows.Cascades.size());
    // A window that holds this cascade alone, as its one cascade and as the view sum.
    CascadeShadowCache::StatsWindow cascadeOnly{};
    cascadeOnly.Cascades[cascade] = windows.Cascades[cascade];
    cascadeOnly.View = windows.Cascades[cascade];
    return FormatCascadeCacheCauseHistogram(cascadeOnly, casterContentVersion);
}

bool IsCascadeCacheStormWindow(const CascadeShadowCache::Stats& window, bool enabled, uint32_t windowFrames)
{
    // A restore of a kept static layer draws only the dynamic casters: it is a hit, as a skip is.
    const uint64_t hits =
        window.Skipped + window.StaticModeCounts[static_cast<size_t>(StaticCasterLayerMode::Restore)];
    // A sustained orbit re-renders every frame for these causes. That is not a storm.
    constexpr CascadeCacheDirtyCause kMotionCauses[] = {CascadeCacheDirtyCause::CameraChanged,
                                                        CascadeCacheDirtyCause::CascadeFitChanged,
                                                        CascadeCacheDirtyCause::CullNotSettled};
    uint64_t motion = 0;
    for (const CascadeCacheDirtyCause cause : kMotionCauses)
        motion += window.CauseCounts[static_cast<size_t>(cause)];
    const uint64_t misses =
        window.Evaluated - window.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::Cached)];
    // The window is camera motion when motion causes make at least this percentage of its misses.
    constexpr uint64_t kMotionMissPercent = 95;
    const bool motionWindow = misses > 0 && motion * 100 >= misses * kMotionMissPercent;
    return enabled && hits == 0 && window.Evaluated >= windowFrames && !motionWindow;
}

} // namespace Engine::Renderer
} // namespace GameEngine
