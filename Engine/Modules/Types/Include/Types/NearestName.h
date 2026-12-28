#pragma once

// Nearest-name suggestions for diagnostics ("did you mean 'X'?"). Shared by
// every surface that validates an authored name against a known set — render
// pipeline resource refs, material shader keywords — so one spelling of the
// suggestion rule serves them all.

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{

// Distance beyond which two names are not plausibly the same typo'd word.
inline constexpr size_t kNearestNameMaxDistance = 2;

/// Levenshtein distance, capped: returns `cap + 1` as soon as the distance is
/// known to exceed `cap`. Suggestions only care about small distances, so the
/// early-out keeps a long candidate list cheap.
inline size_t LevenshteinCapped(std::string_view a, std::string_view b, size_t cap)
{
    const size_t n = a.size();
    const size_t m = b.size();
    if (n > m + cap || m > n + cap)
        return cap + 1;
    std::vector<size_t> prev(m + 1);
    std::vector<size_t> cur(m + 1);
    for (size_t j = 0; j <= m; ++j)
        prev[j] = j;
    for (size_t i = 1; i <= n; ++i)
    {
        cur[0] = i;
        size_t rowMin = cur[0];
        for (size_t j = 1; j <= m; ++j)
        {
            const size_t cost = (a[i - 1] == b[j - 1]) ? 0u : 1u;
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
            rowMin = std::min(rowMin, cur[j]);
        }
        if (rowMin > cap)
            return cap + 1;
        std::swap(prev, cur);
    }
    return prev[m];
}

/// Every candidate at the smallest distance from `target` within `maxDistance`, in range order; empty when nothing is
/// close enough. More than one is a tie that the distance cannot break: a caller that acts on one name must not pick.
template <typename Range>
std::vector<std::string> NearestNames(std::string_view target, const Range& candidates,
                                      size_t maxDistance = kNearestNameMaxDistance)
{
    std::vector<std::string> nearest;
    size_t nearestDistance = maxDistance + 1;
    for (const auto& candidate : candidates)
    {
        const std::string_view candidateName(candidate);
        const size_t distance = LevenshteinCapped(target, candidateName, maxDistance);
        if (distance > maxDistance || distance > nearestDistance)
            continue;
        if (distance < nearestDistance)
        {
            nearest.clear();
            nearestDistance = distance;
        }
        nearest.emplace_back(candidateName);
    }
    return nearest;
}

/// The candidate closest to `target` within `maxDistance`, or an empty string
/// when nothing is close enough. Ties resolve to the first candidate in range
/// order, so the caller controls determinism by ordering its candidates.
template <typename Range>
std::string NearestName(std::string_view target, const Range& candidates,
                        size_t maxDistance = kNearestNameMaxDistance)
{
    std::vector<std::string> nearest = NearestNames(target, candidates, maxDistance);
    return nearest.empty() ? std::string() : std::move(nearest.front());
}

/// " (did you mean 'X'?)" for the nearest candidate, or "" when none is close.
/// Ready to append to a diagnostic sentence.
template <typename Range>
std::string NearestNameSuffix(std::string_view target, const Range& candidates,
                              size_t maxDistance = kNearestNameMaxDistance)
{
    const std::string best = NearestName(target, candidates, maxDistance);
    return best.empty() ? std::string() : (" (did you mean '" + best + "'?)");
}

} // namespace GameEngine
