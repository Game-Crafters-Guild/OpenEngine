#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "Spline/SplineTypes.h"
#include "Mathematics/Interpolation.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Spline;
using namespace GameEngine::Mathematics;

namespace
{

SplineData MakeLinearSpline(Vector3 a, Vector3 b)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint(a);
    s.AddPoint(b);
    RebuildSplineCache(s);
    return s;
}

SplineData MakeLinear3Point(Vector3 a, Vector3 b, Vector3 c)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint(a);
    s.AddPoint(b);
    s.AddPoint(c);
    RebuildSplineCache(s);
    return s;
}

SplineData MakeCatmullRom4Point()
{
    SplineData s;
    s.Type = SplineType::CatmullRom;
    s.AddPoint({0, 0, 0});
    s.AddPoint({10, 0, 0});
    s.AddPoint({20, 0, 10});
    s.AddPoint({30, 0, 10});
    RebuildSplineCache(s);
    return s;
}

constexpr float32 kEps = 0.01f;

// The XZ signed-distance queries measure everywhere with no cutoff.
constexpr float32 kNoCutoff = std::numeric_limits<float32>::infinity();

void ExpectNear(Vector3 a, Vector3 b, float32 tol = kEps)
{
    EXPECT_NEAR(a.x, b.x, tol);
    EXPECT_NEAR(a.y, b.y, tol);
    EXPECT_NEAR(a.z, b.z, tol);
}

} // namespace

// ---- Basic evaluation ----

TEST(SplineEvaluator, LinearEvaluateEndpoints)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    ExpectNear(EvaluatePosition(s, 0.0f), {0, 0, 0});
    ExpectNear(EvaluatePosition(s, 1.0f), {10, 0, 0});
}

TEST(SplineEvaluator, LinearEvaluateMidpoint)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    ExpectNear(EvaluatePosition(s, 0.5f), {5, 0, 0});
}

TEST(SplineEvaluator, Linear3PointMidSegment)
{
    auto s = MakeLinear3Point({0, 0, 0}, {10, 0, 0}, {10, 0, 10});

    // t=0.25 is midpoint of first segment (0→10 on X)
    ExpectNear(EvaluatePosition(s, 0.25f), {5, 0, 0});

    // t=0.75 is midpoint of second segment (10,0,0 → 10,0,10)
    ExpectNear(EvaluatePosition(s, 0.75f), {10, 0, 5});
}

namespace
{

// The parameters the bit-for-bit pins sample: t outside [0, 1] arrives at a segment as an end.
constexpr float32 kPinParameters[] = {-0.25f, 0.0f, 0.2f, 0.37f, 0.5f, 0.81f, 1.0f, 1.5f};

// a + (b - a) * t of the segment that global t falls in, on a three-point spline. It clamps t and
// splits it into a segment and a local t as the evaluator does.
Vector3 SegmentLerp(const std::array<Vector3, 3>& values, float32 t)
{
    const float32 scaled = Math::Clamp01(t) * 2.0f;
    const uint32 segment = std::min(static_cast<uint32>(scaled), 1u);
    const float32 local = scaled - static_cast<float32>(segment);
    const Vector3& a = values[segment];
    const Vector3& b = values[segment + 1u];
    return a + (b - a) * local;
}

void ExpectSameBits(const Vector3& actual, const Vector3& expected, float32 t, const char* what)
{
    EXPECT_EQ(actual.x, expected.x) << what << ", t = " << t;
    EXPECT_EQ(actual.y, expected.y) << what << ", t = " << t;
    EXPECT_EQ(actual.z, expected.z) << what << ", t = " << t;
}

} // namespace

// A linear segment is a + (b - a) * t on each component, bit for bit: far from the origin, where
// the last add rounds coarsely, and near it, where a component crosses zero inside a segment.
TEST(SplineEvaluator, LinearPositionIsTheSegmentLerpBitForBit)
{
    const std::array<Vector3, 3> far = {Vector3{-23456.789f, 1234.5678f, 98765.43f},
                                        Vector3{-23401.31f, 1301.0703f, 98811.97f},
                                        Vector3{-23377.137f, 1288.4141f, 98901.61f}};
    const std::array<Vector3, 3> near = {Vector3{0.447f, -0.3f, 1.2f}, Vector3{-1.49f, 0.25f, -0.8f},
                                         Vector3{0.73f, -0.61f, 0.05f}};
    for (const std::array<Vector3, 3>* points : {&far, &near})
    {
        auto s = MakeLinear3Point((*points)[0], (*points)[1], (*points)[2]);
        for (const float32 t : kPinParameters)
            ExpectSameBits(EvaluatePosition(s, t), SegmentLerp(*points, t), t, points == &far ? "far" : "near");
    }
}

// A frame's rotation and scale are a + (b - a) * t of the segment's two points, bit for bit, with
// components that cross zero inside a segment.
TEST(SplineEvaluator, FrameRotationAndScaleAreTheSegmentLerpBitForBit)
{
    const std::array<Vector3, 3> positions = {Vector3{0.0f, 0.0f, 0.0f}, Vector3{10.0f, 0.0f, 0.0f},
                                              Vector3{20.0f, 0.0f, 5.0f}};
    const std::array<Vector3, 3> rotations = {Vector3{37.25f, -12.5f, 0.447f}, Vector3{-41.3f, 8.75f, -1.49f},
                                              Vector3{5.5f, -0.61f, 179.3f}};
    const std::array<Vector3, 3> scales = {Vector3{1.3f, 0.7f, -0.2f}, Vector3{-0.45f, 1.9f, 0.33f},
                                           Vector3{0.8f, -1.1f, 2.6f}};
    auto s = MakeLinear3Point(positions[0], positions[1], positions[2]);
    for (uint32 point = 0; point < 3u; ++point)
    {
        s.SetPointRotation(point, rotations[point]);
        s.SetPointScale(point, scales[point]);
    }
    std::array<Vector3, 3> storedRotations;
    std::array<Vector3, 3> storedScales;
    for (uint32 point = 0; point < 3u; ++point)
    {
        storedRotations[point] = s.Points[point].Rotation;
        storedScales[point] = s.Points[point].Scale;
    }
    for (const float32 t : kPinParameters)
    {
        const SplineFrame frame = Evaluate(s, t);
        ExpectSameBits(frame.Rotation, SegmentLerp(storedRotations, t), t, "rotation");
        ExpectSameBits(frame.Scale, SegmentLerp(storedScales, t), t, "scale");
    }
}

TEST(SplineEvaluator, LinearFrameForward)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    auto frame = Evaluate(s, 0.5f);
    ExpectNear(frame.Forward, {1, 0, 0});
}

// ---- CatmullRom ----

TEST(SplineEvaluator, CatmullRomEndpoints)
{
    auto s = MakeCatmullRom4Point();
    // CatmullRom passes through control points.
    ExpectNear(EvaluatePosition(s, 0.0f), {0, 0, 0}, 0.1f);
    ExpectNear(EvaluatePosition(s, 1.0f), {30, 0, 10}, 0.1f);
}

TEST(SplineEvaluator, CatmullRomSmoothInterpolation)
{
    auto s = MakeCatmullRom4Point();
    // At the second control point (t ≈ 0.333), should be near (10, 0, 0).
    Vector3 p = EvaluatePosition(s, 1.0f / 3.0f);
    EXPECT_NEAR(p.x, 10.0f, 1.0f);
    EXPECT_NEAR(p.y, 0.0f, 0.1f);
}

// ---- Arc length ----

TEST(SplineEvaluator, ArcLengthLinear)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    EXPECT_NEAR(s.TotalArcLength, 10.0f, 0.1f);
}

TEST(SplineEvaluator, DistanceToParametricLinear)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    EXPECT_NEAR(DistanceToParametric(s, 5.0f), 0.5f, 0.02f);
    EXPECT_NEAR(DistanceToParametric(s, 0.0f), 0.0f, 0.01f);
    EXPECT_NEAR(DistanceToParametric(s, 10.0f), 1.0f, 0.01f);
}

TEST(SplineEvaluator, ParametricToDistanceLinear)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    EXPECT_NEAR(ParametricToDistance(s, 0.5f), 5.0f, 0.1f);
}

TEST(SplineEvaluator, EvaluateAtDistanceLinear)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    auto frame = EvaluateAtDistance(s, 5.0f);
    ExpectNear(frame.Position, {5, 0, 0}, 0.2f);
}

// ---- Closest point ----

TEST(SplineEvaluator, ClosestPointOnLine)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    auto result = FindClosestPoint(s, {5, 5, 0});
    EXPECT_NEAR(result.Position.x, 5.0f, 0.5f);
    EXPECT_NEAR(result.Position.y, 0.0f, 0.1f);
    EXPECT_NEAR(result.Distance, 5.0f, 0.5f);
}

TEST(SplineEvaluator, ClosestPointBeyondEnd)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    auto result = FindClosestPoint(s, {15, 0, 0});
    // Should snap to end of spline
    EXPECT_NEAR(result.Position.x, 10.0f, 0.5f);
}

// ---- Signed distance ----

TEST(SplineEvaluator, SignedDistanceInside)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    // Default radius is 5.0. Point at (5, 2, 0) is 2 units from spline, inside the 5-unit radius.
    float32 sd = SignedDistanceToSpline(s, {5, 2, 0});
    EXPECT_LT(sd, 0.0f); // Inside
}

TEST(SplineEvaluator, SignedDistanceOutside)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    // Point at (5, 10, 0) is 10 units from spline, outside the 5-unit radius.
    float32 sd = SignedDistanceToSpline(s, {5, 10, 0});
    EXPECT_GT(sd, 0.0f); // Outside
}

// ---- Ground-plane (XZ) queries ----
//
// The XZ variants exist for top-down footprints: the curve's altitude must not
// enter the distance, while its Y stays readable as data.

TEST(SplineEvaluator, ClosestPointXZIgnoresAltitudeAndReportsTheCurveY)
{
    // A path 20 units up. In 3-D nothing on the ground is near it; in XZ the
    // point directly below x = 5 sits on it.
    auto s = MakeLinearSpline({0, 20, 0}, {10, 20, 0});

    auto xz = FindClosestPointXZ(s, 5.0f, 0.0f);
    EXPECT_NEAR(xz.Distance, 0.0f, kEps);
    EXPECT_NEAR(xz.Position.x, 5.0f, 0.5f);
    EXPECT_NEAR(xz.Position.y, 20.0f, kEps) << "the XZ query dropped the curve's height";

    // The 3-D query is unchanged and still measures the full separation.
    EXPECT_NEAR(FindClosestPoint(s, {5, 0, 0}).Distance, 20.0f, 0.5f);
}

TEST(SplineEvaluator, SignedDistanceXZIsInsideTheFootprintOfAnElevatedPath)
{
    // Default radius is 5. (5, 2) is 2 units from the path in XZ — inside the
    // footprint — however high the path is authored.
    auto s = MakeLinearSpline({0, 20, 0}, {10, 20, 0});

    EXPECT_LT(SignedDistanceToSplineXZ(s, 5.0f, 2.0f, kNoCutoff), 0.0f);
    EXPECT_GT(SignedDistanceToSplineXZ(s, 5.0f, 9.0f, kNoCutoff), 0.0f); // 9 > radius 5
    EXPECT_GT(SignedDistanceToSpline(s, {5, 0, 2}), 0.0f);    // 3-D: 20 up, outside
}

TEST(SplineEvaluator, ClosestPointXZDoesNotCullTheNearestSegmentByAltitude)
{
    // Segment 2 runs entirely at y = 100 and is the XZ-nearest to (15, 0);
    // segments 0-1 are 9 units away in XZ but sit on the ground. A broad phase
    // that measured segment AABBs in 3-D would reject segment 2 (95 units up,
    // versus a running best of 9) and answer with the ground segment instead.
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({0, 0, 0});
    s.AddPoint({6, 0, 0});
    s.AddPoint({6, 100, 0});
    s.AddPoint({20, 100, 0});
    RebuildSplineCache(s);

    auto xz = FindClosestPointXZ(s, 15.0f, 0.0f);
    EXPECT_NEAR(xz.Distance, 0.0f, 0.3f);
    EXPECT_NEAR(xz.Position.x, 15.0f, 0.3f);
    EXPECT_NEAR(xz.Position.y, 100.0f, 0.3f) << "the broad phase culled the XZ-nearest segment";
}

// Two segments equally near a point: the answer is the first one, also when the box of the other is nearer. So an edit
// of one segment cannot change which of two others answers.
TEST(SplineEvaluator, ClosestPointXZTakesTheFirstOfTwoEquallyNearSegments)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({-5, 0, 0});
    s.AddPoint({-5, 0, 10});
    s.AddPoint({-40, 0, 10});
    s.AddPoint({-40, 0, -40});
    s.AddPoint({5, 0, -40});
    s.AddPoint({5, 0, 0});
    s.AddPoint({5, 0, 10});
    for (SplineControlPoint& point : s.Points)
        point.Radius = 1.0f;
    s.Points.back().Radius = 3.0f;
    RebuildSplineCache(s);

    const ClosestPointResult closest = FindClosestPointXZ(s, 0.0f, 2.0f);
    EXPECT_EQ(closest.SegmentIndex, 0u);
    EXPECT_FLOAT_EQ(closest.Position.x, -5.0f);
}

TEST(SplineEvaluator, SignedDistanceXZIsNegativeInsideAnElevatedClosedLoop)
{
    // A closed loop 50 units up: everything it encloses is inside its footprint,
    // and the falloff band outside it is measured in XZ like the rest.
    SplineData s;
    s.Type = SplineType::Linear;
    s.Closed = true;
    s.AddPoint({-20, 50, -20});
    s.AddPoint({20, 50, -20});
    s.AddPoint({20, 50, 20});
    s.AddPoint({-20, 50, 20});
    RebuildSplineCache(s);

    EXPECT_LT(SignedDistanceToSplineXZ(s, 0.0f, 0.0f, kNoCutoff), 0.0f) << "loop interior read as outside";
    // Just past the edge + radius 5: outside, but by a measurable XZ margin
    // rather than the 50 units of altitude.
    const float32 outside = SignedDistanceToSplineXZ(s, 30.0f, 0.0f, kNoCutoff);
    EXPECT_GT(outside, 0.0f);
    EXPECT_NEAR(outside, 5.0f, 0.5f); // 10 from the edge, less the 5 radius
}

// A winding route of many segments, radius tapering along it, as a long road is authored.
SplineData MakeWindingRoute()
{
    SplineData s;
    s.Type = SplineType::CatmullRom;
    for (uint32 i = 0; i < 24; ++i)
    {
        const float32 t = static_cast<float32>(i) / 23.0f;
        s.AddPoint({-110.0f + 220.0f * t, 3.0f * t, 70.0f * std::sin(t * 9.0f)}, 2.45f + 0.4f * std::cos(t * 13.0f));
    }
    RebuildSplineCache(s);
    return s;
}

TEST(SplineEvaluator, ClosestPointXZOnAWindingRouteMatchesADenseScan)
{
    // The broad phase refines the segment with the nearest bounds first and culls by it. The
    // reference projects onto a 4000-chord polyline of the whole curve (chords about 9 cm on this
    // route). The tolerance is the refinement's own accuracy, 2 cm: an in-order scan of every
    // segment misses the reference by up to 1.7 cm on this grid as well. A wrongly culled segment
    // misses it by metres.
    const SplineData s = MakeWindingRoute();
    constexpr uint32 kChords = 4000;
    std::vector<Vector3> dense(kChords + 1);
    for (uint32 i = 0; i <= kChords; ++i)
        dense[i] = EvaluatePosition(s, static_cast<float32>(i) / kChords);

    for (float32 z = -90.0f; z <= 90.0f; z += 6.0f)
        for (float32 x = -130.0f; x <= 130.0f; x += 6.5f)
        {
            float32 reference = std::numeric_limits<float32>::max();
            for (uint32 i = 0; i < kChords; ++i)
            {
                const float32 dx = dense[i + 1].x - dense[i].x, dz = dense[i + 1].z - dense[i].z;
                const float32 lengthSq = dx * dx + dz * dz;
                const float32 t = lengthSq > 0.0f
                    ? Math::Clamp01(((x - dense[i].x) * dx + (z - dense[i].z) * dz) / lengthSq) : 0.0f;
                reference = std::min(reference, std::hypot(x - (dense[i].x + t * dx), z - (dense[i].z + t * dz)));
            }
            EXPECT_NEAR(FindClosestPointXZ(s, x, z).Distance, reference, 0.02f) << "at (" << x << ", " << z << ")";
        }
}

TEST(SplineEvaluator, SignedDistanceXZCutoffIsExactBelowItAndABoundBeyondIt)
{
    // The cutoff only skips work. Wherever either answer is below the cutoff the two are the same
    // float; elsewhere the cut answer is at or past the cutoff. A closed loop's filled interior is
    // never cut, however far its centre lies from the curve.
    const SplineData route = MakeWindingRoute();
    SplineData loop;
    loop.Type = SplineType::CatmullRom;
    loop.Closed = true;
    for (const Vector3& p : {Vector3{-60, 0, -60}, Vector3{20, 0, -80}, Vector3{70, 0, -10}, Vector3{30, 0, 60},
                             Vector3{-50, 0, 40}})
        loop.AddPoint(p, 3.0f);
    RebuildSplineCache(loop);

    uint32 cut = 0;
    for (const float32 cutoff : {0.0f, 0.9f, 2.2f, 8.0f})
        for (float32 z = -90.0f; z <= 90.0f; z += 2.3f)
            for (float32 x = -130.0f; x <= 130.0f; x += 2.7f)
            {
                const std::array<std::pair<float32, float32>, 3> answers{{
                    {SignedDistanceToSplineBandXZ(route, x, z, kNoCutoff), SignedDistanceToSplineBandXZ(route, x, z, cutoff)},
                    {SignedDistanceToSplineBandXZ(loop, x, z, kNoCutoff), SignedDistanceToSplineBandXZ(loop, x, z, cutoff)},
                    {SignedDistanceToSplineXZ(loop, x, z, kNoCutoff), SignedDistanceToSplineXZ(loop, x, z, cutoff)}}};
                for (const auto& [exact, bounded] : answers)
                {
                    if (exact < cutoff || bounded < cutoff)
                        EXPECT_EQ(bounded, exact) << "cutoff " << cutoff << " at (" << x << ", " << z << ")";
                    else
                        EXPECT_GE(bounded, cutoff) << "cutoff " << cutoff << " at (" << x << ", " << z << ")";
                    cut += bounded != exact ? 1u : 0u;
                }
            }
    EXPECT_GT(cut, 0u) << "no sample was cut off, so the cutoff path went unexercised";
    EXPECT_LT(SignedDistanceToSplineXZ(loop, 5.0f, -5.0f, 0.0f), -20.0f) << "the loop's centre was cut off";
}

// ---- Edge cases ----

TEST(SplineEvaluator, InvalidSpline)
{
    SplineData s;
    s.Type = SplineType::Linear;
    // 0 points — should not crash.
    auto frame = Evaluate(s, 0.5f);
    EXPECT_EQ(frame.Radius, 0.0f);
}

TEST(SplineEvaluator, SinglePoint)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({5, 0, 0});
    // 1 point — invalid but should not crash.
    EXPECT_FALSE(s.IsValid());
}

TEST(SplineEvaluator, ClosedSpline)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.Closed = true;
    s.AddPoint({0, 0, 0});
    s.AddPoint({10, 0, 0});
    s.AddPoint({10, 0, 10});
    RebuildSplineCache(s);

    // 3 points closed = 3 segments. Last segment wraps from (10,0,10) back to (0,0,0).
    EXPECT_EQ(s.GetSegmentCount(), 3u);

    // At t=1.0 we should be back at the start (or near it).
    ExpectNear(EvaluatePosition(s, 0.0f), {0, 0, 0}, 0.1f);
}

// ---- SampleUniform ----

TEST(SplineEvaluator, SampleUniformCount)
{
    auto s = MakeLinearSpline({0, 0, 0}, {10, 0, 0});
    std::vector<SplineFrame> frames;
    SampleUniform(s, 11, frames);
    EXPECT_EQ(frames.size(), 11u);

    // First and last should be at endpoints.
    ExpectNear(frames.front().Position, {0, 0, 0}, 0.2f);
    ExpectNear(frames.back().Position, {10, 0, 0}, 0.2f);
}

// ---- Radius interpolation ----

TEST(SplineEvaluator, RadiusInterpolation)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({0, 0, 0}, 2.0f);
    s.AddPoint({10, 0, 0}, 8.0f);
    RebuildSplineCache(s);

    auto frame = Evaluate(s, 0.5f);
    EXPECT_NEAR(frame.Radius, 5.0f, 0.1f);
}

// ---- Channel sampling (facade over per-point Radius) ----

TEST(SplineEvaluator, SampleChannelWidthAtKnotsAndMidArc)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({0, 0, 0}, 2.0f);
    s.AddPoint({10, 0, 0}, 8.0f);
    RebuildSplineCache(s);

    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, 0.0f, -1.0f), 2.0f, 0.05f);
    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, 5.0f, -1.0f), 5.0f, 0.05f);
    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, 10.0f, -1.0f), 8.0f, 0.05f);
    // Quarter-arc: linear between the knot values, not through the curve basis.
    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, 2.5f, -1.0f), 3.5f, 0.05f);
}

TEST(SplineEvaluator, SampleChannelWidthMultiSegment)
{
    // Two 10-unit segments with radii 2 -> 4 -> 8: mid-arc of each segment
    // interpolates that segment's endpoints only.
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({0, 0, 0}, 2.0f);
    s.AddPoint({10, 0, 0}, 4.0f);
    s.AddPoint({20, 0, 0}, 8.0f);
    RebuildSplineCache(s);

    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, 5.0f, -1.0f), 3.0f, 0.05f);
    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, 10.0f, -1.0f), 4.0f, 0.05f);
    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, 15.0f, -1.0f), 6.0f, 0.05f);
}

TEST(SplineEvaluator, SampleChannelClampsPastTheEnds)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({0, 0, 0}, 2.0f);
    s.AddPoint({10, 0, 0}, 8.0f);
    RebuildSplineCache(s);

    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, -5.0f, -1.0f), 2.0f, 0.05f);
    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth, 50.0f, -1.0f), 8.0f, 0.05f);
}

TEST(SplineEvaluator, SampleChannelUnknownNameReturnsFallback)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({0, 0, 0}, 2.0f);
    s.AddPoint({10, 0, 0}, 8.0f);
    RebuildSplineCache(s);

    EXPECT_EQ(SampleChannelAtDistance(s, HashStringId("speed"), 5.0f, 7.5f), 7.5f);
}

TEST(SplineEvaluator, SampleChannelInvalidSplineReturnsFallback)
{
    SplineData s;
    s.Type = SplineType::Linear;
    s.AddPoint({5, 0, 0}, 2.0f); // 1 point — invalid
    EXPECT_EQ(SampleChannelAtDistance(s, SplineChannels::kWidth, 0.0f, 3.25f), 3.25f);
}

// ---- Width envelope (the gizmo offsets by the sampled half-width at arc distances) ----

TEST(SplineEvaluator, EnvelopeHalfWidthMatchesLerpAtMidArc)
{
    // Two knots carrying the demo's authored taper 1.5 -> 3.0: the envelope
    // half-width at mid-arc is the lerp midpoint.
    {
        SplineData s;
        s.Type = SplineType::Linear;
        s.AddPoint({0, 0, 0}, 1.5f);
        s.AddPoint({12, 0, 0}, 3.0f);
        RebuildSplineCache(s);
        EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth,
                                            0.5f * s.TotalArcLength, -1.0f),
                    2.25f, 0.05f);
    }

    // Unequal segment lengths split parametric t from arc distance: knots at
    // x = 0, 2, 20 put mid-ARC 8 m into the second segment (fraction 8/18),
    // while parametric mid sits exactly on the middle knot. Sampling must
    // resolve distance through the arc-length LUT, not t = distance / length.
    {
        SplineData s;
        s.Type = SplineType::Linear;
        s.AddPoint({0, 0, 0}, 1.5f);
        s.AddPoint({2, 0, 0}, 2.25f);
        s.AddPoint({20, 0, 0}, 3.0f);
        RebuildSplineCache(s);
        const float32 expected = 2.25f + (3.0f - 2.25f) * (8.0f / 18.0f);
        EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth,
                                            0.5f * s.TotalArcLength, -1.0f),
                    expected, 0.05f);
    }
}

TEST(SplineEvaluator, EnvelopeWidthOnCurvedSplineSamplesByArcLength)
{
    // Genuinely curved CatmullRom with the 1.5 -> 3.0 taper. The knots mirror
    // about x = 10, so both segments have equal arc length and mid-arc lands
    // exactly on the middle knot — its authored half-width, reached only
    // through the arc-length LUT on a curve where arc and parametric diverge.
    SplineData s;
    s.Type = SplineType::CatmullRom;
    s.AddPoint({0, 0, 0}, 1.5f);
    s.AddPoint({10, 0, 10}, 2.25f);
    s.AddPoint({20, 0, 0}, 3.0f);
    RebuildSplineCache(s);

    // Longer than the straight chord run (2 * sqrt(200) ~ 28.28): the spline
    // actually bows, so the LUT is doing real work.
    EXPECT_GT(s.TotalArcLength, 28.5f);
    EXPECT_NEAR(SampleChannelAtDistance(s, SplineChannels::kWidth,
                                        0.5f * s.TotalArcLength, -1.0f),
                2.25f, 0.05f);

    // Quarter-arc sits strictly inside the first segment: strictly between its
    // endpoint half-widths (also fails if a sabotaged sampler clamps to knots).
    const float32 quarter = SampleChannelAtDistance(s, SplineChannels::kWidth,
                                                    0.25f * s.TotalArcLength, -1.0f);
    EXPECT_GT(quarter, 1.5f);
    EXPECT_LT(quarter, 2.25f);
}

// ---- Degenerate inputs (NaN guards) ----
//
// Three authorable degeneracies can hand glm::normalize a vector it cannot
// normalize and poison the frame: a tangent exactly parallel to the frame's
// world-up reference (a vertical spline), a zero raw tangent from coincident
// consecutive control points (a double-added point), and a raw tangent whose
// squared length is not finite, from control points outside the usable float
// range. The last one arrives two ways: an infinite component normalizes to
// NaN, while finite components whose squares merely overflow normalize to a
// zero vector that then collapses the whole basis.

namespace
{

void ExpectFiniteOrthonormalFrame(const SplineData& s, float32 t)
{
    const SplineFrame frame = Evaluate(s, t);
    const Vector3 f = frame.Forward;
    const Vector3 r = frame.Right;
    const Vector3 u = frame.Up;

    EXPECT_TRUE(std::isfinite(f.x) && std::isfinite(f.y) && std::isfinite(f.z))
        << "Forward at t=" << t << " = (" << f.x << ", " << f.y << ", " << f.z << ")";
    EXPECT_TRUE(std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.z))
        << "Right at t=" << t << " = (" << r.x << ", " << r.y << ", " << r.z << ")";
    EXPECT_TRUE(std::isfinite(u.x) && std::isfinite(u.y) && std::isfinite(u.z))
        << "Up at t=" << t << " = (" << u.x << ", " << u.y << ", " << u.z << ")";

    constexpr float32 kBasisTol = 1.0e-3f;
    EXPECT_NEAR(Vector3::Dot(f, f), 1.0f, kBasisTol) << "|Forward|^2 at t=" << t;
    EXPECT_NEAR(Vector3::Dot(r, r), 1.0f, kBasisTol) << "|Right|^2 at t=" << t;
    EXPECT_NEAR(Vector3::Dot(u, u), 1.0f, kBasisTol) << "|Up|^2 at t=" << t;
    EXPECT_NEAR(Vector3::Dot(f, r), 0.0f, kBasisTol) << "Forward.Right at t=" << t;
    EXPECT_NEAR(Vector3::Dot(f, u), 0.0f, kBasisTol) << "Forward.Up at t=" << t;
    EXPECT_NEAR(Vector3::Dot(r, u), 0.0f, kBasisTol) << "Right.Up at t=" << t;
}

// Sweeps parameters at and around the degenerate ones: for the coincident-point
// splines below, t = 0 and t = 1/3 land inside the zero-length segment while
// the rest land in the healthy one.
void ExpectFiniteOrthonormalSweep(const SplineData& s)
{
    for (float32 t : {0.0f, 0.25f, 1.0f / 3.0f, 0.5f, 0.75f, 1.0f})
        ExpectFiniteOrthonormalFrame(s, t);
}

} // namespace

TEST(SplineEvaluator, VerticalTangentLinearFrameIsFinite)
{
    // Straight up +Y: Cross(worldUp, forward) is exactly zero at every t.
    auto s = MakeLinearSpline({0, 0, 0}, {0, 10, 0});
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, VerticalTangentBezierFrameIsFinite)
{
    // Vertical handles on vertically stacked points: the derivative is +Y
    // (nonzero) for all t in [0,1].
    SplineData s;
    s.Type = SplineType::CubicBezier;
    s.AddPoint({0, 0, 0});
    s.AddPoint({0, 10, 0});
    s.SetPointTangents(0, {0, -3, 0}, {0, 3, 0});
    s.SetPointTangents(1, {0, -3, 0}, {0, 3, 0});
    RebuildSplineCache(s);
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, VerticalTangentCatmullRomFrameIsFinite)
{
    // All points on the Y axis: the tangent is vertical (and nonzero) at every
    // sampled t.
    SplineData s;
    s.Type = SplineType::CatmullRom;
    s.AddPoint({0, 0, 0});
    s.AddPoint({0, 5, 0});
    s.AddPoint({0, 10, 0});
    RebuildSplineCache(s);
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, CoincidentPointsLinearTangentIsFinite)
{
    // Double-added point: segment 0 has zero length, so its raw tangent is
    // exactly zero at every t.
    auto s = MakeLinear3Point({5, 0, 5}, {5, 0, 5}, {15, 0, 5});
    ExpectFiniteOrthonormalSweep(s);

    // Pin the fallback's IDENTITY, not just finiteness: a degenerate tangent
    // falls back to +Z by contract — changing the fallback axis must be a
    // deliberate edit, not a silent one.
    const SplineFrame frame = Evaluate(s, 0.0f);
    EXPECT_NEAR(frame.Forward.z, 1.0f, 1.0e-5f);
}

TEST(SplineEvaluator, NearVerticalTangentKeepsPrimaryFrame)
{
    // 1 degree off vertical: INSIDE the old dead-code constant's cone
    // (0.001 = sin^2 of ~1.8 degrees) but four orders of magnitude above the
    // numerical floor (1e-8), so the PRIMARY up reference must produce the
    // frame. Widening kMinFrameCrossLengthSq back toward 0.001 turns this
    // red — that is the pin.
    const float32 tilt = 1.0f * 3.14159265f / 180.0f;
    auto s = MakeLinear3Point({0, 0, 0},
                              {10.0f * std::sin(tilt), 10.0f * std::cos(tilt), 0},
                              {20.0f * std::sin(tilt), 20.0f * std::cos(tilt), 0});
    const SplineFrame frame = Evaluate(s, 0.5f);
    // Primary reference is world up: Right = normalize(Cross(up, forward)),
    // which for this tilt lies along -Z (LH, +Y up, forward tilted +X from +Y).
    EXPECT_NEAR(frame.Right.z, -1.0f, 1.0e-3f);
    EXPECT_NEAR(Vector3::Dot(frame.Right, frame.Right), 1.0f, 1.0e-3f);
}

TEST(SplineEvaluator, CoincidentPointsBezierTangentIsFinite)
{
    // Double-added point with default zero handles: all four control points of
    // segment 0 coincide, so the raw derivative is zero at every t. (Zero
    // handles also zero the derivative at the exact ends of segment 1.)
    SplineData s;
    s.Type = SplineType::CubicBezier;
    s.AddPoint({5, 0, 5});
    s.AddPoint({5, 0, 5});
    s.AddPoint({15, 0, 5});
    RebuildSplineCache(s);
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, CoincidentPointsCatmullRomTangentIsFinite)
{
    // Clamped ends make segment 0's context p0 == p1 == p2, so its raw tangent
    // is (p3 - p2) * t * (1.5t - 1): exactly zero at t = 0, and vanishingly
    // small around local t = 2/3 (global t = 1/3).
    SplineData s;
    s.Type = SplineType::CatmullRom;
    s.AddPoint({5, 0, 5});
    s.AddPoint({5, 0, 5});
    s.AddPoint({15, 0, 5});
    RebuildSplineCache(s);
    ExpectFiniteOrthonormalSweep(s);
}

namespace
{
constexpr float32 kInf = std::numeric_limits<float32>::infinity();

// Squaring this overflows fp32 (max ~3.4e38) while the value itself stays a
// perfectly ordinary float, so the raw tangent is finite but its squared
// length is not.
constexpr float32 kOverflowingCoord = 1.0e30f;
} // namespace

TEST(SplineEvaluator, InfiniteControlPointLinearTangentIsFinite)
{
    // An infinite coordinate makes the raw tangent infinite, so its squared
    // length is infinite too: a threshold test alone accepts that as "long
    // enough" and normalizes it into NaN.
    auto s = MakeLinear3Point({0, 0, 0}, {kInf, 0, 0}, {20, 0, 0});
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, InfiniteControlPointBezierTangentIsFinite)
{
    SplineData s;
    s.Type = SplineType::CubicBezier;
    s.AddPoint({0, 0, 0});
    s.AddPoint({kInf, 0, 0});
    s.SetPointTangents(0, {-3, 0, 0}, {3, 0, 0});
    s.SetPointTangents(1, {-3, 0, 0}, {3, 0, 0});
    RebuildSplineCache(s);
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, InfiniteControlPointCatmullRomTangentIsFinite)
{
    SplineData s;
    s.Type = SplineType::CatmullRom;
    s.AddPoint({0, 0, 0});
    s.AddPoint({kInf, 0, 0});
    s.AddPoint({20, 0, 0});
    RebuildSplineCache(s);
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, OverflowingControlPointLinearTangentIsFinite)
{
    // Finite coordinates, infinite squared length: normalizing yields a zero
    // vector rather than a NaN, which reads as a valid unit forward and then
    // collapses Right and Up into NaN inside the frame build.
    auto s = MakeLinear3Point({0, 0, 0},
                              {kOverflowingCoord, 0, 0},
                              {2.0f * kOverflowingCoord, 0, 0});
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, OverflowingControlPointBezierTangentIsFinite)
{
    SplineData s;
    s.Type = SplineType::CubicBezier;
    s.AddPoint({0, 0, 0});
    s.AddPoint({kOverflowingCoord, 0, 0});
    s.SetPointTangents(0, {-3, 0, 0}, {kOverflowingCoord, 0, 0});
    s.SetPointTangents(1, {-kOverflowingCoord, 0, 0}, {3, 0, 0});
    RebuildSplineCache(s);
    ExpectFiniteOrthonormalSweep(s);
}

TEST(SplineEvaluator, OverflowingControlPointCatmullRomTangentIsFinite)
{
    // The Catmull-Rom tangent is a scaled difference of the surrounding
    // points, so at these coordinates it overflows at mid-segment too, not
    // only at the ends.
    SplineData s;
    s.Type = SplineType::CatmullRom;
    s.AddPoint({0, 0, 0});
    s.AddPoint({kOverflowingCoord, 0, 0});
    s.AddPoint({2.0f * kOverflowingCoord, 0, 0});
    RebuildSplineCache(s);
    ExpectFiniteOrthonormalSweep(s);
}

// Control: coordinates far larger than any real scene, but whose squares stay
// inside fp32, so the raw tangent is perfectly healthy. Rejecting this would
// mean the finite test had started swallowing working input, and it is the
// only test here that must pass on both sides of the guard change.
TEST(SplineEvaluator, LargeButFiniteControlPointsKeepTheirFrame)
{
    constexpr float32 kLarge = 1.0e10f; // squared = 1e20, comfortably finite
    auto s = MakeLinear3Point({0, 0, 0}, {kLarge, 0, 0}, {2.0f * kLarge, 0, 0});
    ExpectFiniteOrthonormalSweep(s);

    const SplineFrame frame = Evaluate(s, 0.5f);
    EXPECT_NEAR(frame.Forward.x, 1.0f, 1.0e-5f);
}

TEST(SplineEvaluator, ZeroHandleCubicBezierKeepsSegmentDirectionAtEndsAndMidKnots)
{
    SplineData roadX;
    roadX.Type = SplineType::CubicBezier;
    roadX.AddPoint({0.0f, 0.0f, 0.0f});
    roadX.AddPoint({3.0f, 0.0f, 0.0f});
    roadX.AddPoint({6.0f, 0.0f, 0.0f});
    RebuildSplineCache(roadX);

    constexpr float32 kTol = 1.0e-4f;
    for (const float32 param : {0.0f, 1.0e-6f, 0.5f, 1.0f - 1.0e-6f, 1.0f})
        ExpectNear(Evaluate(roadX, param).Forward, {1.0f, 0.0f, 0.0f}, kTol);

    std::vector<SplineFrame> frames;
    SampleUniform(roadX, 7u, frames);
    ASSERT_EQ(frames.size(), 7u);
    for (const SplineFrame& frame : frames)
        ExpectNear(frame.Forward, {1.0f, 0.0f, 0.0f}, kTol);

    SplineData roadNegZ;
    roadNegZ.Type = SplineType::CubicBezier;
    roadNegZ.AddPoint({0.0f, 0.0f, 6.0f});
    roadNegZ.AddPoint({0.0f, 0.0f, 3.0f});
    roadNegZ.AddPoint({0.0f, 0.0f, 0.0f});
    RebuildSplineCache(roadNegZ);

    for (const float32 param : {0.0f, 0.5f, 1.0f})
        ExpectNear(Evaluate(roadNegZ, param).Forward, {0.0f, 0.0f, -1.0f}, kTol);

    SampleUniform(roadNegZ, 7u, frames);
    ASSERT_EQ(frames.size(), 7u);
    for (const SplineFrame& frame : frames)
        ExpectNear(frame.Forward, {0.0f, 0.0f, -1.0f}, kTol);
}

TEST(SplineEvaluator, SingleZeroHandleCubicBezierUsesLimitingControlDirection)
{
    constexpr float32 kTol = 1.0e-4f;

    // Start handle zero, end handle non-zero: limit at t = 0 follows p2 - p0.
    SplineData zeroStart;
    zeroStart.Type = SplineType::CubicBezier;
    zeroStart.AddPoint({0.0f, 0.0f, 0.0f});
    zeroStart.AddPoint({6.0f, 0.0f, 0.0f});
    zeroStart.SetPointTangents(1, {-3.0f, 0.0f, 2.0f}, {0.0f, 0.0f, 0.0f});
    RebuildSplineCache(zeroStart);
    ExpectNear(Evaluate(zeroStart, 0.0f).Forward, Vector3(3.0f, 0.0f, 2.0f).Normalize(), kTol);
    ExpectNear(Evaluate(zeroStart, 1.0f).Forward, Vector3(3.0f, 0.0f, -2.0f).Normalize(), kTol);

    // End handle zero, start handle non-zero: limit at t = 1 follows p3 - p1.
    SplineData zeroEnd;
    zeroEnd.Type = SplineType::CubicBezier;
    zeroEnd.AddPoint({0.0f, 0.0f, 0.0f});
    zeroEnd.AddPoint({6.0f, 0.0f, 0.0f});
    zeroEnd.SetPointTangents(0, {0.0f, 0.0f, 0.0f}, {3.0f, 0.0f, 2.0f});
    RebuildSplineCache(zeroEnd);
    ExpectNear(Evaluate(zeroEnd, 0.0f).Forward, Vector3(3.0f, 0.0f, 2.0f).Normalize(), kTol);
    ExpectNear(Evaluate(zeroEnd, 1.0f).Forward, Vector3(3.0f, 0.0f, -2.0f).Normalize(), kTol);

    // Both handles collapsed onto one endpoint: third-order leg still follows p3 - p0.
    SplineData collapsedStart;
    collapsedStart.Type = SplineType::CubicBezier;
    collapsedStart.AddPoint({0.0f, 0.0f, 0.0f});
    collapsedStart.AddPoint({6.0f, 0.0f, 0.0f});
    collapsedStart.SetPointTangents(1, {-6.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
    RebuildSplineCache(collapsedStart);
    ExpectNear(Evaluate(collapsedStart, 0.0f).Forward, {1.0f, 0.0f, 0.0f}, kTol);

    SplineData collapsedEnd;
    collapsedEnd.Type = SplineType::CubicBezier;
    collapsedEnd.AddPoint({0.0f, 0.0f, 0.0f});
    collapsedEnd.AddPoint({6.0f, 0.0f, 0.0f});
    collapsedEnd.SetPointTangents(0, {0.0f, 0.0f, 0.0f}, {6.0f, 0.0f, 0.0f});
    RebuildSplineCache(collapsedEnd);
    ExpectNear(Evaluate(collapsedEnd, 1.0f).Forward, {1.0f, 0.0f, 0.0f}, kTol);
}

// The ground bake and the closest-point search skip a segment by its box, so no point of the curve may leave it.
TEST(SplineEvaluator, ASegmentBoxHoldsItsWholeCurve)
{
    // Sharp bends: the curve passes its control points and turns between the samples of the box.
    const std::vector<Vector3> points = {{0.0f, 8.2f, 0.0f},    {74.0f, 8.9f, 36.8f}, {32.7f, 8.9f, 72.4f},
                                         {56.9f, 10.8f, 113.5f}, {81.6f, 12.4f, 66.0f}, {41.4f, 13.4f, 49.1f},
                                         {22.0f, 13.6f, -22.7f}, {100.1f, 14.1f, -81.3f}};
    for (const SplineType type : {SplineType::CatmullRom, SplineType::CubicBezier, SplineType::Linear})
        for (const bool closed : {false, true})
        {
            SplineData spline;
            spline.Type = type;
            spline.Closed = closed;
            for (const Vector3& point : points)
                spline.AddPoint(point, 2.0f);
            for (uint32 point = 0; type == SplineType::CubicBezier && point < points.size(); ++point)
                spline.SetPointTangents(point, {-37.0f, 3.0f, 25.0f}, {41.0f, -2.0f, 29.0f});
            RebuildSplineCache(spline);
            constexpr uint32 kSteps = 1000;
            const uint32 segments = spline.GetSegmentCount();
            for (uint32 step = 0; step <= segments * kSteps; ++step)
            {
                const uint32 segment = std::min(step / kSteps, segments - 1u);
                const Vector3 at = EvaluatePosition(spline, static_cast<float32>(step) / static_cast<float32>(segments * kSteps));
                const AABB& box = spline.SegmentBounds[segment];
                const Vector3 radius(2.0f, 2.0f, 2.0f);
                const Vector3 low = at - radius - box.min;
                const Vector3 high = box.max - at - radius;
                ASSERT_GE(std::min({low.x, low.y, low.z, high.x, high.y, high.z}), 0.0f)
                    << "type " << static_cast<int>(type) << ", closed " << closed << ", segment " << segment << ", step "
                    << step % kSteps;
            }
        }
}
