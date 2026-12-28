#include "Animation/ClipSampling.h"

#include "Mathematics/Interpolation.h"

#include <algorithm>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace GameEngine
{
namespace Animation
{

namespace
{

// The segment of sorted `keys` that holds `time`: k0 is the last key at or before `time`, so at a key's own time
// alpha is 0 and the pose is that key. Of two keys at one time, the later one is k0. `keys` is not empty.
struct KeySegment
{
    const AnimKeyframe& k0;
    const AnimKeyframe& k1;
    float32 dt;
    float32 alpha;
    AnimInterp interp;
};

KeySegment FindKeySegment(std::span<const AnimKeyframe> keys, AnimInterp channelInterp, float32 time)
{
    const auto nextKey = std::ranges::upper_bound(keys, time, {}, &AnimKeyframe::time);
    size_t hi = static_cast<size_t>(nextKey - keys.begin());
    const size_t lo = (hi == 0) ? 0 : (hi - 1);
    if (hi >= keys.size())
        hi = keys.size() - 1;

    const AnimKeyframe& k0 = keys[lo];
    const AnimKeyframe& k1 = keys[hi];
    const float32 dt = k1.time - k0.time;
    const float32 alpha = (dt > 0.0f) ? Math::Clamp01((time - k0.time) / dt) : 0.0f;
    return {k0, k1, dt, alpha, k0.hasSegmentInterpOverride ? k0.segmentInterp : channelInterp};
}

} // namespace

float32 SampleMorphWeight(std::span<const AnimKeyframe> keys, AnimInterp interp, float32 time)
{
    if (keys.empty())
        return 0.0f;

    const KeySegment s = FindKeySegment(keys, interp, time);
    if (s.interp == AnimInterp::Step || s.alpha <= 0.0f)
        return s.k0.translation[0];
    if (s.interp == AnimInterp::CubicSpline)
        return Math::WeightedKeyBezier(s.k0.translation[0], s.k0.outTangent[0], s.k0.outWeight[0], s.k1.translation[0],
                                       s.k1.inTangent[0], s.k1.inWeight[0], s.dt, s.alpha);
    return s.k0.translation[0] + (s.k1.translation[0] - s.k0.translation[0]) * s.alpha;
}

void SampleBoneKeys(std::span<const AnimKeyframe> keys, AnimPath path, AnimInterp interp, float32 time,
                    PoseSampleWorkspace::TRS& local)
{
    if (path == AnimPath::MorphWeight || keys.empty())
        return;

    const KeySegment s = FindKeySegment(keys, interp, time);
    const AnimKeyframe& k0 = s.k0;
    const AnimKeyframe& k1 = s.k1;
    const float32 dt = s.dt;
    const float32 alpha = s.alpha;
    const bool useStep = (s.interp == AnimInterp::Step) || (alpha <= 0.0f);

    if (path == AnimPath::Translation)
    {
        const glm::vec3 value0(k0.translation[0], k0.translation[1], k0.translation[2]);
        if (useStep)
        {
            local.t = value0;
        }
        else if (s.interp == AnimInterp::CubicSpline)
        {
            local.t = glm::vec3(
                Math::WeightedKeyBezier(value0.x, k0.outTangent[0], k0.outWeight[0], k1.translation[0], k1.inTangent[0], k1.inWeight[0], dt, alpha),
                Math::WeightedKeyBezier(value0.y, k0.outTangent[1], k0.outWeight[1], k1.translation[1], k1.inTangent[1], k1.inWeight[1], dt, alpha),
                Math::WeightedKeyBezier(value0.z, k0.outTangent[2], k0.outWeight[2], k1.translation[2], k1.inTangent[2], k1.inWeight[2], dt, alpha));
        }
        else
        {
            const glm::vec3 value1(k1.translation[0], k1.translation[1], k1.translation[2]);
            local.t = glm::mix(value0, value1, alpha);
        }
    }
    else if (path == AnimPath::Scale)
    {
        const glm::vec3 value0(k0.scale[0], k0.scale[1], k0.scale[2]);
        if (useStep)
        {
            local.s = value0;
        }
        else if (s.interp == AnimInterp::CubicSpline)
        {
            local.s = glm::vec3(
                Math::WeightedKeyBezier(value0.x, k0.outTangent[0], k0.outWeight[0], k1.scale[0], k1.inTangent[0], k1.inWeight[0], dt, alpha),
                Math::WeightedKeyBezier(value0.y, k0.outTangent[1], k0.outWeight[1], k1.scale[1], k1.inTangent[1], k1.inWeight[1], dt, alpha),
                Math::WeightedKeyBezier(value0.z, k0.outTangent[2], k0.outWeight[2], k1.scale[2], k1.inTangent[2], k1.inWeight[2], dt, alpha));
        }
        else
        {
            const glm::vec3 value1(k1.scale[0], k1.scale[1], k1.scale[2]);
            local.s = glm::mix(value0, value1, alpha);
        }
    }
    else
    {
        const glm::quat value0(k0.rotation[3], k0.rotation[0], k0.rotation[1], k0.rotation[2]);
        if (useStep)
        {
            // A cubic key can be off unit length; the cubic path below normalizes too.
            local.r = (s.interp == AnimInterp::CubicSpline) ? glm::normalize(value0) : value0;
        }
        else if (s.interp == AnimInterp::CubicSpline)
        {
            const glm::quat q(
                Math::WeightedKeyBezier(value0.w, k0.outTangent[3], k0.outWeight[3], k1.rotation[3], k1.inTangent[3], k1.inWeight[3], dt, alpha),
                Math::WeightedKeyBezier(value0.x, k0.outTangent[0], k0.outWeight[0], k1.rotation[0], k1.inTangent[0], k1.inWeight[0], dt, alpha),
                Math::WeightedKeyBezier(value0.y, k0.outTangent[1], k0.outWeight[1], k1.rotation[1], k1.inTangent[1], k1.inWeight[1], dt, alpha),
                Math::WeightedKeyBezier(value0.z, k0.outTangent[2], k0.outWeight[2], k1.rotation[2], k1.inTangent[2], k1.inWeight[2], dt, alpha));
            local.r = glm::normalize(q);
        }
        else
        {
            const glm::quat value1(k1.rotation[3], k1.rotation[0], k1.rotation[1], k1.rotation[2]);
            local.r = glm::slerp(value0, value1, alpha);
        }
    }
}

} // namespace Animation
} // namespace GameEngine
