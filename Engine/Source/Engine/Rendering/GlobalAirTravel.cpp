#include "GlobalAirTravel.h"

#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "WindFieldData.h"

#include <algorithm>
#include <limits>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer::WindDetails
{
namespace
{

struct LocalProfileSample
{
    Mathematics::Vector3 Velocity;
    bool Calm = true;
};

Mathematics::Vector3 KnotVelocity(const Wind::WindLayer& layer)
{
    const Mathematics::Vector2 horizontal = layer.Velocity();
    return Mathematics::Vector3(horizontal.x, layer.VerticalSpeed, horizontal.y);
}

bool IsZeroVelocity(const Mathematics::Vector3& velocity)
{
    return velocity.x == 0.0f && velocity.y == 0.0f && velocity.z == 0.0f;
}

Mathematics::Vector3 LerpLayerVelocity(const Wind::WindLayer& low, const Wind::WindLayer& high, float32 heightMeters)
{
    const float32 blend = (heightMeters - low.HeightMeters) / (high.HeightMeters - low.HeightMeters);
    const Mathematics::Vector2 horizontal = Mathematics::Lerp(low.Velocity(), high.Velocity(), blend);
    const float32 vertical = low.VerticalSpeed + (high.VerticalSpeed - low.VerticalSpeed) * blend;
    return Mathematics::Vector3(horizontal.x, vertical, horizontal.y);
}

// Steady wind and point-query calm flag in local East/Up/North meters per second at one height.
// `Exact` matches WindQuery::SampleMean point-query semantics; `Left` and `Right` evaluate the
// one-sided limits where an open segment is calm iff both endpoints are zero.
LocalProfileSample ProfileLocalSample(const Wind::WindQuery& profile, float32 heightMeters, GlobalAirTravelLimit limit)
{
    if (limit == GlobalAirTravelLimit::Exact)
    {
        const Mathematics::Vector3 velocity = profile.SampleMeanAtHeight(heightMeters).Velocity;
        return {velocity, IsZeroVelocity(velocity)};
    }

    const auto knots = profile.HeightProfile();
    const uint32 lastIndex = profile.Settings().LayerCount;

    if (limit == GlobalAirTravelLimit::Left)
    {
        if (!(heightMeters > knots[0u].HeightMeters))
        {
            const Mathematics::Vector3 velocity = KnotVelocity(knots[0u]);
            return {velocity, IsZeroVelocity(velocity)};
        }
        if (heightMeters > knots[lastIndex].HeightMeters)
        {
            const Mathematics::Vector3 velocity = KnotVelocity(knots[lastIndex]);
            return {velocity, IsZeroVelocity(velocity)};
        }
        uint32 index = 0u;
        while (index < lastIndex && heightMeters > knots[index + 1u].HeightMeters)
            ++index;
        const Wind::WindLayer& low = knots[index];
        const Wind::WindLayer& high = knots[index + 1u];
        const Mathematics::Vector3 velocity =
            heightMeters == high.HeightMeters ? KnotVelocity(high) : LerpLayerVelocity(low, high, heightMeters);
        const bool calm = IsZeroVelocity(KnotVelocity(low)) && IsZeroVelocity(KnotVelocity(high));
        return {velocity, calm};
    }

    if (!(heightMeters >= knots[0u].HeightMeters))
    {
        const Mathematics::Vector3 velocity = KnotVelocity(knots[0u]);
        return {velocity, IsZeroVelocity(velocity)};
    }
    if (heightMeters >= knots[lastIndex].HeightMeters)
    {
        const Mathematics::Vector3 velocity = KnotVelocity(knots[lastIndex]);
        return {velocity, IsZeroVelocity(velocity)};
    }
    uint32 index = 0u;
    while (index < lastIndex && heightMeters >= knots[index + 1u].HeightMeters)
        ++index;
    const Wind::WindLayer& low = knots[index];
    const Wind::WindLayer& high = knots[index + 1u];
    const Mathematics::Vector3 velocity =
        heightMeters == low.HeightMeters ? KnotVelocity(low) : LerpLayerVelocity(low, high, heightMeters);
    const bool calm = IsZeroVelocity(KnotVelocity(low)) && IsZeroVelocity(KnotVelocity(high));
    return {velocity, calm};
}

void AppendProfileHeights(const Wind::WindQuery& profile, bool trackZeroCrossings, std::vector<GlobalAirTravelKnot>& out)
{
    const auto knots = profile.HeightProfile();
    const uint32 count = profile.Settings().LayerCount + 1u;
    for (uint32 i = 0u; i < count; ++i)
    {
        if (i > 0u && knots[i].HeightMeters == knots[i - 1u].HeightMeters)
            continue;
        const float32 height = knots[i].HeightMeters;
        out.push_back({height, GlobalAirTravelLimit::Left, true, {}});
        out.push_back({height, GlobalAirTravelLimit::Exact, true, {}});
        out.push_back({height, GlobalAirTravelLimit::Right, true, {}});
    }

    if (!trackZeroCrossings)
        return;

    for (uint32 i = 0u; i + 1u < count; ++i)
    {
        const Wind::WindLayer& low = knots[i];
        const Wind::WindLayer& high = knots[i + 1u];
        if (high.HeightMeters <= low.HeightMeters)
            continue;
        const Mathematics::Vector3 lowVelocity = KnotVelocity(low);
        const Mathematics::Vector3 highVelocity = KnotVelocity(high);
        if (IsZeroVelocity(lowVelocity) || IsZeroVelocity(highVelocity))
            continue;
        const Mathematics::Vector3 delta = highVelocity - lowVelocity;
        const float32 deltaLengthSquared = Mathematics::Vector3::Dot(delta, delta);
        if (deltaLengthSquared <= 0.0f)
            continue;
        const float32 fraction = -Mathematics::Vector3::Dot(lowVelocity, delta) / deltaLengthSquared;
        if (fraction > 0.0f && fraction < 1.0f)
        {
            const float32 zeroHeight = low.HeightMeters + (high.HeightMeters - low.HeightMeters) * fraction;
            if (ProfileLocalSample(profile, zeroHeight, GlobalAirTravelLimit::Exact).Calm)
            {
                out.push_back({zeroHeight, GlobalAirTravelLimit::Left, true, {}});
                out.push_back({zeroHeight, GlobalAirTravelLimit::Exact, true, {}});
                out.push_back({zeroHeight, GlobalAirTravelLimit::Right, true, {}});
            }
        }
    }
}

bool KnotOrder(const GlobalAirTravelKnot& first, const GlobalAirTravelKnot& second)
{
    if (first.HeightMeters != second.HeightMeters)
        return first.HeightMeters < second.HeightMeters;
    if (first.Limit != second.Limit)
        return static_cast<uint8>(first.Limit) < static_cast<uint8>(second.Limit);
    return first.Active && !second.Active;
}

bool SameKnotPosition(const GlobalAirTravelKnot& first, const GlobalAirTravelKnot& second)
{
    return first.HeightMeters == second.HeightMeters && first.Limit == second.Limit;
}

float64 TravelDistance(const Mathematics::Vector3F64& first, const Mathematics::Vector3F64& second)
{
    return (first - second).Length();
}

constexpr float64 kCollinearToleranceMeters = 1.0e-9;

void CollapseSameHeightKnots(std::vector<GlobalAirTravelKnot>& knots)
{
    std::size_t write = 0u;
    std::size_t read = 0u;
    while (read < knots.size())
    {
        const float32 height = knots[read].HeightMeters;
        std::size_t groupEnd = read + 1u;
        while (groupEnd < knots.size() && knots[groupEnd].HeightMeters == height)
            ++groupEnd;

        const std::size_t groupCount = groupEnd - read;
        if (groupCount == 1u)
        {
            GlobalAirTravelKnot sole = knots[read];
            sole.Limit = GlobalAirTravelLimit::Exact;
            knots[write++] = sole;
        }
        else if (groupCount == 2u)
        {
            const GlobalAirTravelKnot first = knots[read];
            const GlobalAirTravelKnot second = knots[read + 1u];
            if (TravelDistance(first.LocalTravelMeters, second.LocalTravelMeters) <= kCollinearToleranceMeters)
            {
                GlobalAirTravelKnot merged = (second.Limit == GlobalAirTravelLimit::Exact) ? second : first;
                merged.Limit = GlobalAirTravelLimit::Exact;
                merged.Active = first.Active || second.Active;
                knots[write++] = merged;
            }
            else
            {
                knots[write++] = first;
                knots[write++] = second;
            }
        }
        else
        {
            const GlobalAirTravelKnot left = knots[read];
            GlobalAirTravelKnot exact = knots[read + 1u];
            const GlobalAirTravelKnot right = knots[read + 2u];
            const bool leftMatchesExact =
                TravelDistance(left.LocalTravelMeters, exact.LocalTravelMeters) <= kCollinearToleranceMeters;
            const bool exactMatchesRight =
                TravelDistance(exact.LocalTravelMeters, right.LocalTravelMeters) <= kCollinearToleranceMeters;
            if (leftMatchesExact && exactMatchesRight)
            {
                exact.Active = left.Active || exact.Active || right.Active;
                knots[write++] = exact;
            }
            else if (leftMatchesExact)
            {
                exact.Active = left.Active || exact.Active;
                knots[write++] = exact;
                knots[write++] = right;
            }
            else if (exactMatchesRight)
            {
                exact.Active = exact.Active || right.Active;
                knots[write++] = left;
                knots[write++] = exact;
            }
            else
            {
                knots[write++] = left;
                knots[write++] = exact;
                knots[write++] = right;
            }
        }
        read = groupEnd;
    }
    knots.resize(write);
}

// Maximum L2 error in meters introduced anywhere along the height axis by deleting knot `index`.
float64 KnotRemovalError(std::span<const GlobalAirTravelKnot> knots, std::size_t index)
{
    const std::size_t count = knots.size();
    if (count <= 1u || index >= count)
        return std::numeric_limits<float64>::infinity();

    const GlobalAirTravelKnot& current = knots[index];
    const bool hasPreviousAtSameHeight = index > 0u && knots[index - 1u].HeightMeters == current.HeightMeters;
    const bool hasNextAtSameHeight = index + 1u < count && knots[index + 1u].HeightMeters == current.HeightMeters;
    const bool inThreeKnotTriple =
        (hasPreviousAtSameHeight && hasNextAtSameHeight) ||
        (hasNextAtSameHeight && index + 2u < count && knots[index + 2u].HeightMeters == current.HeightMeters) ||
        (hasPreviousAtSameHeight && index >= 2u && knots[index - 2u].HeightMeters == current.HeightMeters);

    if (inThreeKnotTriple)
    {
        if (current.Limit == GlobalAirTravelLimit::Exact)
            return TravelDistance(current.LocalTravelMeters, knots[index + 1u].LocalTravelMeters);
        return std::numeric_limits<float64>::infinity();
    }

    if (hasPreviousAtSameHeight || hasNextAtSameHeight)
    {
        if (current.Limit == GlobalAirTravelLimit::Left && hasNextAtSameHeight)
            return TravelDistance(current.LocalTravelMeters, knots[index + 1u].LocalTravelMeters);
        if (current.Limit == GlobalAirTravelLimit::Right && hasPreviousAtSameHeight)
            return TravelDistance(current.LocalTravelMeters, knots[index - 1u].LocalTravelMeters);
        return std::numeric_limits<float64>::infinity();
    }

    if (index == 0u)
        return TravelDistance(current.LocalTravelMeters, knots[1u].LocalTravelMeters);
    if (index + 1u == count)
        return TravelDistance(current.LocalTravelMeters, knots[count - 2u].LocalTravelMeters);

    const GlobalAirTravelKnot& previousKnot = knots[index - 1u];
    const GlobalAirTravelKnot& nextKnot = knots[index + 1u];
    const float64 span = static_cast<float64>(nextKnot.HeightMeters) - static_cast<float64>(previousKnot.HeightMeters);
    if (span <= 0.0)
        return std::numeric_limits<float64>::infinity();
    const float64 blend =
        (static_cast<float64>(current.HeightMeters) - static_cast<float64>(previousKnot.HeightMeters)) / span;
    const Mathematics::Vector3F64 expected =
        previousKnot.LocalTravelMeters + (nextKnot.LocalTravelMeters - previousKnot.LocalTravelMeters) * blend;
    return TravelDistance(current.LocalTravelMeters, expected);
}

void PruneRedundantInactiveKnots(std::vector<GlobalAirTravelKnot>& knots)
{
    CollapseSameHeightKnots(knots);
    bool removed = true;
    while (removed && knots.size() > 1u)
    {
        removed = false;
        for (std::size_t i = 0u; i < knots.size();)
        {
            if (!knots[i].Active && KnotRemovalError(knots, i) <= kCollinearToleranceMeters)
            {
                knots.erase(knots.begin() + static_cast<std::ptrdiff_t>(i));
                CollapseSameHeightKnots(knots);
                removed = true;
            }
            else
            {
                ++i;
            }
        }
    }
}

void EnforceKnotCap(std::vector<GlobalAirTravelKnot>& knots)
{
    while (knots.size() > kMaxGlobalAirTravelKnots)
    {
        std::size_t bestIndex = knots.size();
        float64 bestError = std::numeric_limits<float64>::infinity();
        for (std::size_t i = 0u; i < knots.size(); ++i)
        {
            if (knots[i].Active)
                continue;
            const float64 error = KnotRemovalError(knots, i);
            if (error < bestError)
            {
                bestError = error;
                bestIndex = i;
            }
        }
        if (bestIndex == knots.size())
        {
            for (std::size_t i = 0u; i < knots.size(); ++i)
            {
                const float64 error = KnotRemovalError(knots, i);
                if (error < bestError)
                {
                    bestError = error;
                    bestIndex = i;
                }
            }
        }
        if (bestIndex == knots.size())
            break;
        knots.erase(knots.begin() + static_cast<std::ptrdiff_t>(bestIndex));
        CollapseSameHeightKnots(knots);
    }
}

} // namespace

Wind::WindSample GlobalLocalMeanSample(const WindFieldData& data, float32 heightMeters, GlobalAirTravelLimit limit)
{
    Wind::WindSample baseSample{};
    if (data.FirstOverlay > 0u)
    {
        const ExtractedWindVolume& base = data.Volumes[data.FirstOverlay - 1u];
        const LocalProfileSample sample = ProfileLocalSample(base.Profile, heightMeters, limit);
        baseSample.Velocity = sample.Velocity;
        baseSample.Gustiness = sample.Calm ? 0.0f : base.Volume.Turbulence;
    }

    WindBlendState state = BeginWindBlend(baseSample, false);
    for (const ExtractedWindVolume& volume : data.Overlays())
    {
        if (!volume.Volume.IsGlobal)
            continue;
        const float32 influence = Math::Clamp01(volume.Volume.Weight);
        if (influence <= 0.0f)
            continue;
        const LocalProfileSample sample = ProfileLocalSample(volume.Profile, heightMeters, limit);
        BlendWindVolume(state, volume.Volume, influence, sample.Velocity, sample.Velocity, sample.Calm);
    }

    return FinishWindBlend(state);
}

Mathematics::Vector3F64 SampleGlobalTravelLocal(std::span<const GlobalAirTravelKnot> knots, float32 heightMeters,
                                                GlobalAirTravelLimit limit)
{
    if (knots.empty())
        return {};
    if (!(heightMeters >= knots.front().HeightMeters))
        return knots.front().LocalTravelMeters;
    if (heightMeters > knots.back().HeightMeters)
        return knots.back().LocalTravelMeters;

    const auto upperIterator = std::lower_bound(
        knots.begin(), knots.end(), heightMeters,
        [](const GlobalAirTravelKnot& knot, float32 height) { return knot.HeightMeters < height; });
    const std::size_t upper = static_cast<std::size_t>(upperIterator - knots.begin());
    if (upper >= knots.size())
        return knots.back().LocalTravelMeters;
    if (knots[upper].HeightMeters == heightMeters)
    {
        const std::size_t first = upper;
        std::size_t last = upper;
        while (last + 1u < knots.size() && knots[last + 1u].HeightMeters == heightMeters)
            ++last;

        if (limit == GlobalAirTravelLimit::Left)
            return knots[first].LocalTravelMeters;
        if (limit == GlobalAirTravelLimit::Right)
            return knots[last].LocalTravelMeters;

        for (std::size_t i = first; i <= last; ++i)
        {
            if (knots[i].Limit == GlobalAirTravelLimit::Exact)
                return knots[i].LocalTravelMeters;
        }
        for (std::size_t i = first; i <= last; ++i)
        {
            if (knots[i].Limit == GlobalAirTravelLimit::Right)
                return knots[i].LocalTravelMeters;
        }
        return knots[first].LocalTravelMeters;
    }

    if (upper == 0u)
        return knots.front().LocalTravelMeters;
    const GlobalAirTravelKnot& low = knots[upper - 1u];
    const GlobalAirTravelKnot& high = knots[upper];
    const float64 blend = (static_cast<float64>(heightMeters) - static_cast<float64>(low.HeightMeters)) /
                          (static_cast<float64>(high.HeightMeters) - static_cast<float64>(low.HeightMeters));
    return low.LocalTravelMeters + (high.LocalTravelMeters - low.LocalTravelMeters) * blend;
}

void AdvanceGlobalAirTravel(const WindFieldData* previous, float64 stepSeconds, WindFieldData& next)
{
    next.GlobalAirTravel.clear();
    if (stepSeconds <= 0.0)
    {
        if (previous)
            next.GlobalAirTravel.assign(previous->GlobalAirTravel.begin(), previous->GlobalAirTravel.end());
        return;
    }

    bool hasGlobal = next.FirstOverlay > 0u;
    if (hasGlobal)
        AppendProfileHeights(next.Volumes[next.FirstOverlay - 1u].Profile, false, next.GlobalAirTravel);
    for (const ExtractedWindVolume& volume : next.Overlays())
    {
        if (!volume.Volume.IsGlobal)
            continue;
        hasGlobal = true;
        const bool trackZeroCrossings =
            volume.Volume.BlendMode == Components::WindVolumeBlendMode::Additive && volume.Volume.Weight > 0.0f;
        AppendProfileHeights(volume.Profile, trackZeroCrossings, next.GlobalAirTravel);
    }

    if (!hasGlobal)
    {
        if (previous)
        {
            next.GlobalAirTravel.assign(previous->GlobalAirTravel.begin(), previous->GlobalAirTravel.end());
            for (GlobalAirTravelKnot& knot : next.GlobalAirTravel)
                knot.Active = false;
        }
        return;
    }

    // Preserve prior bends across knot moves, removals, and disappearing overlays by uniting
    // previous travel knots with the current frame's active global velocity knots.
    if (previous)
    {
        for (const GlobalAirTravelKnot& oldKnot : previous->GlobalAirTravel)
            next.GlobalAirTravel.push_back({oldKnot.HeightMeters, oldKnot.Limit, false, {}});
    }

    std::sort(next.GlobalAirTravel.begin(), next.GlobalAirTravel.end(), KnotOrder);
    const auto uniqueEnd = std::unique(next.GlobalAirTravel.begin(), next.GlobalAirTravel.end(), SameKnotPosition);
    next.GlobalAirTravel.erase(uniqueEnd, next.GlobalAirTravel.end());

    for (GlobalAirTravelKnot& knot : next.GlobalAirTravel)
    {
        const Mathematics::Vector3F64 start =
            previous ? SampleGlobalTravelLocal(previous->GlobalAirTravel, knot.HeightMeters, knot.Limit)
                     : Mathematics::Vector3F64{};
        const Mathematics::Vector3 velocity = GlobalLocalMeanSample(next, knot.HeightMeters, knot.Limit).Velocity;
        knot.LocalTravelMeters = start + Mathematics::Vector3F64(velocity) * stepSeconds;
    }

    PruneRedundantInactiveKnots(next.GlobalAirTravel);
    EnforceKnotCap(next.GlobalAirTravel);
}

} // namespace GameEngine::Engine::Renderer::WindDetails
