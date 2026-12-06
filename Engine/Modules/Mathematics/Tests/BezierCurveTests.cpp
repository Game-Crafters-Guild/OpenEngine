#include "Mathematics/BezierCurve.h"

#include <cmath>
#include <limits>
#include <optional>

#include <gtest/gtest.h>

using GameEngine::Math::CubicBezierDirection;
using GameEngine::Math::CubicBezierTangent;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr float kDirectionTolerance = 1.0e-4f;

void ExpectDirectionNear(const std::optional<Vector3>& actual, const Vector3& expected)
{
    ASSERT_TRUE(actual.has_value());
    EXPECT_NEAR(actual->x, expected.x, kDirectionTolerance);
    EXPECT_NEAR(actual->y, expected.y, kDirectionTolerance);
    EXPECT_NEAR(actual->z, expected.z, kDirectionTolerance);
    EXPECT_NEAR(actual->LengthSquared(), 1.0f, kDirectionTolerance);
}

} // namespace

TEST(BezierCurveTests, DirectionMatchesNormalizedDerivativeOnRegularSegment)
{
    const Vector3 p0(0.0f, 0.0f, 0.0f);
    const Vector3 p1(2.0f, 1.0f, 3.0f);
    const Vector3 p2(5.0f, -1.0f, 4.0f);
    const Vector3 p3(8.0f, 0.0f, 1.0f);

    for (const float parameter : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f})
    {
        const Vector3 expected = CubicBezierTangent(p0, p1, p2, p3, parameter).Normalize();
        ExpectDirectionNear(CubicBezierDirection(p0, p1, p2, p3, parameter), expected);
    }
}

TEST(BezierCurveTests, ZeroHandlesKeepSegmentDirectionAtAndNearEnds)
{
    const Vector3 startX(0.0f, 0.0f, 0.0f);
    const Vector3 endX(6.0f, 0.0f, 0.0f);
    for (const float parameter : {0.0f, 1.0e-6f, 0.5f, 1.0f - 1.0e-6f, 1.0f})
    {
        ExpectDirectionNear(CubicBezierDirection(startX, startX, endX, endX, parameter),
                            Vector3(1.0f, 0.0f, 0.0f));
    }

    const Vector3 startNegativeZ(0.0f, 0.0f, 6.0f);
    const Vector3 endNegativeZ(0.0f, 0.0f, 0.0f);
    for (const float parameter : {0.0f, 1.0e-6f, 0.5f, 1.0f - 1.0e-6f, 1.0f})
    {
        ExpectDirectionNear(
            CubicBezierDirection(startNegativeZ, startNegativeZ, endNegativeZ, endNegativeZ, parameter),
            Vector3(0.0f, 0.0f, -1.0f));
    }
}

TEST(BezierCurveTests, SingleZeroHandleFollowsSecondOrderControlLeg)
{
    const Vector3 p0(0.0f, 0.0f, 0.0f);
    const Vector3 p3(6.0f, 0.0f, 0.0f);

    // Zero start handle (p1 == p0): t = 0 follows p2 - p0.
    const Vector3 handleIn(3.0f, 0.0f, 2.0f);
    ExpectDirectionNear(CubicBezierDirection(p0, p0, handleIn, p3, 0.0f),
                        Vector3(3.0f, 0.0f, 2.0f).Normalize());
    ExpectDirectionNear(CubicBezierDirection(p0, p0, handleIn, p3, 1.0f),
                        Vector3(3.0f, 0.0f, -2.0f).Normalize());

    // Zero end handle (p2 == p3): t = 1 follows p3 - p1.
    const Vector3 handleOut(3.0f, 0.0f, 2.0f);
    ExpectDirectionNear(CubicBezierDirection(p0, handleOut, p3, p3, 0.0f),
                        Vector3(3.0f, 0.0f, 2.0f).Normalize());
    ExpectDirectionNear(CubicBezierDirection(p0, handleOut, p3, p3, 1.0f),
                        Vector3(3.0f, 0.0f, -2.0f).Normalize());
}

TEST(BezierCurveTests, CollapsedHandlesUseThirdOrderLeg)
{
    const Vector3 origin(0.0f, 0.0f, 0.0f);
    const Vector3 target(6.0f, 0.0f, 0.0f);

    // Both handles collapsed onto p0: third-order leg at t = 0 follows p3 - p0.
    ExpectDirectionNear(CubicBezierDirection(origin, origin, origin, target, 0.0f),
                        Vector3(1.0f, 0.0f, 0.0f));

    // Both handles collapsed onto p3: third-order leg at t = 1 follows p3 - p0.
    ExpectDirectionNear(CubicBezierDirection(origin, target, target, target, 1.0f),
                        Vector3(1.0f, 0.0f, 0.0f));

    // Far from the world origin, p0-relative De Casteljau preserves precision.
    const Vector3 offset(1.0e5f, 0.0f, -1.0e5f);
    ExpectDirectionNear(CubicBezierDirection(offset, offset, offset, offset + target, 0.0f),
                        Vector3(1.0f, 0.0f, 0.0f));
    ExpectDirectionNear(CubicBezierDirection(offset, offset + target, offset + target, offset + target, 1.0f),
                        Vector3(1.0f, 0.0f, 0.0f));
}

TEST(BezierCurveTests, InteriorZeroDerivativeUsesSubCurveLimit)
{
    // Stationary inflection at t = 0.5: first and second derivatives both vanish,
    // while the third-order leg points along +X.
    const Vector3 inflection0(0.0f, 0.0f, 0.0f);
    const Vector3 inflection1(6.0f, 0.0f, 0.0f);
    const Vector3 inflection2(0.0f, 0.0f, 0.0f);
    const Vector3 inflection3(6.0f, 0.0f, 0.0f);
    const Vector3 inflectionTangent =
        CubicBezierTangent(inflection0, inflection1, inflection2, inflection3, 0.5f);
    EXPECT_NEAR(inflectionTangent.LengthSquared(), 0.0f, 1.0e-6f);
    ExpectDirectionNear(CubicBezierDirection(inflection0, inflection1, inflection2, inflection3, 0.5f),
                        Vector3(1.0f, 0.0f, 0.0f));

    // Cusp at t = 0.5: first derivative vanishes, second-order forward leg points along -X.
    const Vector3 cusp0(0.0f, 0.0f, 0.0f);
    const Vector3 cusp1(3.0f, 0.0f, 2.0f);
    const Vector3 cusp2(3.0f, 0.0f, 0.0f);
    const Vector3 cusp3(0.0f, 0.0f, 2.0f);
    EXPECT_NEAR(CubicBezierTangent(cusp0, cusp1, cusp2, cusp3, 0.5f).LengthSquared(), 0.0f, 1.0e-6f);
    ExpectDirectionNear(CubicBezierDirection(cusp0, cusp1, cusp2, cusp3, 0.5f), Vector3(-1.0f, 0.0f, 0.0f));
}

TEST(BezierCurveTests, CoincidentAndNonFiniteInputsReturnNullopt)
{
    const Vector3 coincident(5.0f, 0.0f, 5.0f);
    for (const float parameter : {0.0f, 0.5f, 1.0f})
        EXPECT_FALSE(CubicBezierDirection(coincident, coincident, coincident, coincident, parameter).has_value());

    constexpr float kInfinity = std::numeric_limits<float>::infinity();
    constexpr float kQuietNaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float kOverflowingCoordinate = 1.0e30f;

    const Vector3 zero(0.0f, 0.0f, 0.0f);
    const Vector3 endX(6.0f, 0.0f, 0.0f);

    EXPECT_FALSE(CubicBezierDirection(zero, Vector3(kInfinity, 0.0f, 0.0f), endX, endX, 0.0f).has_value());
    EXPECT_FALSE(CubicBezierDirection(zero, zero, Vector3(kInfinity, 0.0f, 0.0f), endX, 0.0f).has_value());
    EXPECT_FALSE(CubicBezierDirection(zero, Vector3(kQuietNaN, 0.0f, 0.0f), endX, endX, 0.5f).has_value());
    EXPECT_FALSE(CubicBezierDirection(zero, zero, endX, endX, kQuietNaN).has_value());

    // Overflowing finite coordinates square to infinity and must return nullopt rather than fall through.
    EXPECT_FALSE(
        CubicBezierDirection(zero, Vector3(kOverflowingCoordinate, 0.0f, 0.0f), zero, endX, 0.0f).has_value());
    EXPECT_FALSE(
        CubicBezierDirection(zero, zero, Vector3(0.0f, 0.0f, kOverflowingCoordinate), endX, 0.0f).has_value());

    // Large finite coordinates whose squares remain finite stay valid.
    constexpr float kLargeFinite = 1.0e10f;
    ExpectDirectionNear(
        CubicBezierDirection(zero, zero, Vector3(kLargeFinite, 0.0f, 0.0f), Vector3(kLargeFinite, 0.0f, 0.0f), 0.0f),
        Vector3(1.0f, 0.0f, 0.0f));
}
