#pragma once

// Parts of the periodic [CascadeCache] log lines: one miss-cause histogram form for the view's Info line and for the
// storm Warning of one cascade, so the two cannot drift, and the rule that selects the Warning. They are outside the
// cache and the pass file, so tests check the text and the rule without a device.

#include "Engine/Rendering/CascadeShadowCache.h"

#include <cstdint>
#include <string>

namespace GameEngine
{
namespace Engine::Renderer
{

// The short name of a cause in the [CascadeCache] histogram and the [ShadowStaticLayer] verify line ("first", "casters").
const char* CascadeCacheDirtyCauseName(CascadeCacheDirtyCause cause);

// The name of a kept static layer's render mode in the same two lines ("restore", "capture", "full").
const char* StaticCasterLayerModeName(StaticCasterLayerMode mode);

// One view window's miss causes in Evaluate's order, then each evaluated cascade's static layer renders by mode
// ("first 1 ... casters 3@v41 ... | kept c0 restore 280 capture 1 full 19 c1 ..."). The caster count prints next to
// the world's caster content version: a fast-climbing version is churn, a still one a record that never committed.
std::string FormatCascadeCacheCauseHistogram(const CascadeShadowCache::StatsWindow& windows,
                                             uint64_t casterContentVersion);

// The same histogram for one cascade of the window: that cascade's miss causes and kept modes, not the view's sum.
std::string FormatCascadeCacheCauseHistogramForCascade(const CascadeShadowCache::StatsWindow& windows,
                                                       uint32_t cascade, uint64_t casterContentVersion);

// True when an enabled cache's full window of one cascade is an invalidation storm: no evaluation is a hit (a skip or
// a restore of a kept static layer), and camera motion does not explain the misses. `windowFrames` is the minimum
// number of evaluations in a full window.
bool IsCascadeCacheStormWindow(const CascadeShadowCache::Stats& window, bool enabled, uint32_t windowFrames);

} // namespace Engine::Renderer
} // namespace GameEngine
