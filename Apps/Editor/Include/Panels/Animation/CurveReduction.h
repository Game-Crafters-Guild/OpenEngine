#pragma once

#include "Animation/ClipSampling.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <span>
#include <vector>

namespace GameEngine
{
// Evaluate must return the error between the original and proposed curve at T.
// Sampling is always against the original, so accepted removals cannot compound
// the error budget by using an already simplified curve as their reference.
template<class Key, class EvaluateError, class Eligible>
std::vector<Key> ReduceCurveKeys(const std::vector<Key>& original, float maxSpacing,
                                float tolerance, EvaluateError evaluateError, Eligible eligible)
{
    // One copy preserves the reference curve while candidates are edited in place.
    // Returning the named buffer uses NRVO (or a vector move), not a second key copy.
    auto work = original;
    if (work.size() < 3 || !std::isfinite(tolerance) || tolerance < 0.0f || !std::isfinite(maxSpacing))
        return work;
    for (size_t i = 1; i < original.size(); ++i)
        if (!std::isfinite(original[i - 1].time) || !std::isfinite(original[i].time) ||
            original[i].time <= original[i - 1].time) return work;

    bool progressed = true;
    while (progressed)
    {
        progressed = false;
        for (size_t i = 1; i + 1 < work.size();)
        {
            const float start = work[i - 1].time;
            const float end = work[i + 1].time;
            if (!eligible(work[i]) || (maxSpacing > 0.0f && end - start > maxSpacing)) { ++i; continue; }
            const Key removed = work[i];
            work.erase(work.begin() + static_cast<std::ptrdiff_t>(i));
            bool acceptable = true;
            // Include both sides of every original segment (discontinuities)
            // and interior samples (drawn splines can bow between their keys).
            const auto firstRight = std::lower_bound(original.begin() + 1, original.end(), start,
                [](const Key& key, float time) { return key.time < time; });
            for (size_t segment = static_cast<size_t>(firstRight - original.begin());
                 segment < original.size() && acceptable; ++segment)
            {
                const float a = original[segment - 1].time;
                const float b = original[segment].time;
                if (a > end) break;
                for (int step = 0; step <= 16 && acceptable; ++step)
                {
                    const float t = a + (b - a) * (static_cast<float>(step) / 16.0f);
                    const float error = evaluateError(original, work, t);
                    acceptable = std::isfinite(error) && error <= tolerance;
                }
                if (acceptable)
                {
                    const float error = evaluateError(original, work, std::nextafter(b, a));
                    acceptable = std::isfinite(error) && error <= tolerance;
                }
            }
            if (acceptable) progressed = true;
            else { work.insert(work.begin() + static_cast<std::ptrdiff_t>(i), removed); ++i; }
        }
    }
    return work;
}

/// The largest of `differences`, or infinity when one is not finite, so that ReduceCurveKeys keeps the key.
/// std::max of a list keeps a NaN only when it comes first.
inline float LargestKeyDifference(std::initializer_list<float> differences)
{
    float largest = 0.0f;
    for (const float difference : differences)
        largest = std::isfinite(difference) ? std::max(largest, difference) : std::numeric_limits<float>::infinity();
    return largest;
}

/// The largest difference, in key units, between what playback shows of two key lists of one channel at `time`:
/// per component of the sampled translation, scale, rotation or weight. q and -q are one rotation, so the
/// rotations are compared with their signs matched. Simplify uses it as its EvaluateError.
inline float PlaybackKeyError(std::span<const Animation::AnimKeyframe> original,
                              std::span<const Animation::AnimKeyframe> candidate,
                              Animation::AnimPath path, Animation::AnimInterp interp, float time)
{
    using Animation::AnimPath;
    if (path == AnimPath::MorphWeight)
        return std::fabs(Animation::SampleMorphWeight(original, interp, time) -
                         Animation::SampleMorphWeight(candidate, interp, time));

    Animation::PoseSampleWorkspace::TRS a;
    Animation::PoseSampleWorkspace::TRS b;
    Animation::SampleBoneKeys(original, path, interp, time, a);
    Animation::SampleBoneKeys(candidate, path, interp, time, b);
    if (path == AnimPath::Translation || path == AnimPath::Scale)
    {
        const glm::vec3 d = glm::abs(path == AnimPath::Translation ? a.t - b.t : a.s - b.s);
        return LargestKeyDifference({d.x, d.y, d.z});
    }
    const glm::quat matched = glm::dot(a.r, b.r) < 0.0f ? -b.r : b.r;
    return LargestKeyDifference({std::fabs(a.r.w - matched.w), std::fabs(a.r.x - matched.x),
                                 std::fabs(a.r.y - matched.y), std::fabs(a.r.z - matched.z)});
}
} // namespace GameEngine
