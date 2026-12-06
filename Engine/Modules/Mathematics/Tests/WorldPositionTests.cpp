#include "Mathematics/WorldPosition.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>

using GameEngine::Mathematics::kWorldSectorSize;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector3F64;
using GameEngine::Mathematics::Vector3Int;
using GameEngine::Mathematics::WorldPosition;

namespace
{

// Sectors at 300 km and at 1e9 m, each sign.
constexpr int32_t kFarSectors[] = {293, -293, 976562, -976562};

// The terrain decode's 32-bit split (CBTDeepDecode.h, DecodeDeep): floor(x / 1024 + 0.5) in floats.
int32_t DecodeSplit(float meters)
{
    constexpr float kInvSector = 1.0f / static_cast<float>(kWorldSectorSize);
    return static_cast<int32_t>(std::floor(meters * kInvSector + 0.5f));
}

void ExpectLocalInRange(float local)
{
    EXPECT_GE(local, -512.0f);
    EXPECT_LT(local, 512.0f);
}

} // namespace

TEST(WorldPositionTests, FromSectorThenToSectorGivesBackTheSectorAndTheLocal)
{
    const float locals[] = {-512.0f, -0.25f, 0.0f, 123.456f, std::nextafter(512.0f, 0.0f)};
    for (const int32_t sector : kFarSectors)
    {
        for (const float local : locals)
        {
            const Vector3Int inSector(sector, -sector, sector);
            const Vector3 inLocal(local, local, local);
            Vector3Int outSector;
            Vector3 outLocal;
            WorldPosition::FromSector(inSector, inLocal).ToSector(outSector, outLocal);
            EXPECT_EQ(outSector, inSector) << "sector " << sector << " local " << local;
            EXPECT_EQ(outLocal.x, inLocal.x);
            EXPECT_EQ(outLocal.y, inLocal.y);
            EXPECT_EQ(outLocal.z, inLocal.z);
        }
    }
}

TEST(WorldPositionTests, TheSectorRangeHoldsTheLastInt32SectorsOnEachAxisAndRefusesPastThemNanAndInfinity)
{
    const double lastInside = static_cast<double>(INT32_MAX - 1) * kWorldSectorSize;
    const double firstPast = static_cast<double>(INT32_MAX) * kWorldSectorSize;
    const double lowestInside = static_cast<double>(INT32_MIN + 1) * kWorldSectorSize;
    const double lowestPast = static_cast<double>(INT32_MIN) * kWorldSectorSize;
    EXPECT_TRUE((WorldPosition{}.IsInSectorRange()));
    EXPECT_TRUE((WorldPosition{lastInside, lowestInside, lastInside}.IsInSectorRange()));
    for (const double past : {firstPast, lowestPast, std::nan(""), HUGE_VAL, -HUGE_VAL})
    {
        EXPECT_FALSE((WorldPosition{past, 0.0, 0.0}.IsInSectorRange())) << past;
        EXPECT_FALSE((WorldPosition{0.0, past, 0.0}.IsInSectorRange())) << past;
        EXPECT_FALSE((WorldPosition{0.0, 0.0, past}.IsInSectorRange())) << past;
    }
}

TEST(WorldPositionTests, ToSectorThenFromSectorIsWithinTwoToTheMinusSixteenMeters)
{
    const double kBound = std::ldexp(1.0, -16);
    for (const int32_t sector : kFarSectors)
    {
        const double base = static_cast<double>(sector) * kWorldSectorSize;
        // A stride that is not a binary fraction, over three sectors.
        for (int32_t step = -2000; step <= 2000; ++step)
        {
            const double x = base + static_cast<double>(step) * 0.7681234567;
            const WorldPosition position{x, -x, x};
            Vector3Int outSector;
            Vector3 outLocal;
            position.ToSector(outSector, outLocal);
            ExpectLocalInRange(outLocal.x);
            ExpectLocalInRange(outLocal.y);
            const WorldPosition back = WorldPosition::FromSector(outSector, outLocal);
            EXPECT_LE(std::abs(back.X - position.X), kBound) << "x " << x;
            EXPECT_LE(std::abs(back.Y - position.Y), kBound) << "y " << -x;
        }
    }
}

TEST(WorldPositionTests, ALocalThatRoundsToHalfASectorMovesToTheNextSector)
{
    // 512 - 2^-20 m is a double whose local rounds to 512.0f in 32 bits.
    const double justBelowHalf = 512.0 - std::ldexp(1.0, -20);
    Vector3Int outSector;
    Vector3 outLocal;
    WorldPosition{justBelowHalf, -justBelowHalf - kWorldSectorSize, justBelowHalf}.ToSector(outSector, outLocal);
    EXPECT_EQ(outSector, Vector3Int(1, -1, 1));
    EXPECT_EQ(outLocal.x, -512.0f);
    EXPECT_EQ(outLocal.y, -512.0f);
    EXPECT_LE(std::abs(WorldPosition::FromSector(outSector, outLocal).X - justBelowHalf), std::ldexp(1.0, -16));
}

TEST(WorldPositionTests, ToSectorEqualsTheDecodeSplitForThirtyTwoBitPositions)
{
    for (const int32_t sector : kFarSectors)
    {
        const float center = static_cast<float>(static_cast<double>(sector) * kWorldSectorSize);
        // Every half-sector tie and the floats on each side of it, over three sectors.
        for (int32_t half = -3; half <= 3; ++half)
        {
            const float tie = center + static_cast<float>(half) * 512.0f;
            for (const float x : {std::nextafter(tie, -INFINITY), tie, std::nextafter(tie, INFINITY), tie + 0.3f * 512.0f})
            {
                Vector3Int outSector;
                Vector3 outLocal;
                WorldPosition::FromVector3(Vector3(x, x, x)).ToSector(outSector, outLocal);
                EXPECT_EQ(outSector.x, DecodeSplit(x)) << "x " << x;
            }
        }
    }

    // 299,519.99 m is not a 32-bit float: the double split gives 292, the decode's float of it 293.
    const double nearTie = 299519.99;
    Vector3Int outSector;
    Vector3 outLocal;
    WorldPosition{nearTie, 0.0, 0.0}.ToSector(outSector, outLocal);
    EXPECT_EQ(outSector.x, 292);
    EXPECT_EQ(DecodeSplit(static_cast<float>(nearTie)), 293);
}

TEST(WorldPositionTests, OffsetsAreComputedInDoubles)
{
    const WorldPosition far{1.0e9, -1.0e9, 3.0e8};
    const WorldPosition moved = far + Vector3(0.25f, -0.5f, 0.125f);
    EXPECT_EQ(moved, (WorldPosition{1.0e9 + 0.25, -1.0e9 - 0.5, 3.0e8 + 0.125}));
    const Vector3 offset = moved - far;
    EXPECT_EQ(offset.x, 0.25f);
    EXPECT_EQ(offset.y, -0.5f);
    EXPECT_EQ(offset.z, 0.125f);
}

TEST(WorldPositionTests, ADoubleOffsetIsAddedWithoutRoundingToFloat)
{
    // 0.0123 m is not a binary fraction, so a float of it, or of the sum, moves the result.
    const WorldPosition far{300000.0, -6.371e6, 2.0e6};
    const WorldPosition moved = far + Vector3F64(0.0123, -0.0123, 1.0e7);
    EXPECT_EQ(moved, (WorldPosition{300000.0 + 0.0123, -6.371e6 - 0.0123, 2.0e6 + 1.0e7}));
}

TEST(WorldPositionTests, TheExactOffsetKeepsAMillimeterAtTenThousandKilometers)
{
    // 1e7 + 2^-10 m (0.98 mm) between two far points, each value exact in a double. A float keeps
    // 1 m steps at 1e7 m, so the float offset is 1e7 m and loses the millimeter.
    const double kSpan = 1.0e7 + std::ldexp(1.0, -10);
    const WorldPosition from{6.0e6, -6.0e6, 2.0e6};
    const WorldPosition to{6.0e6 + kSpan, -6.0e6 - kSpan, 2.0e6 + kSpan};
    const Vector3F64 exact = to.ExactOffsetFrom(from);
    EXPECT_EQ(exact.X, 10000000.0009765625);
    EXPECT_EQ(exact.Y, -10000000.0009765625);
    EXPECT_EQ(exact.Z, 10000000.0009765625);
    const Vector3 rounded = to - from;
    EXPECT_EQ(rounded.x, 1.0e7f);
    EXPECT_EQ(rounded.y, -1.0e7f);
    EXPECT_EQ(rounded.z, 1.0e7f);
}

TEST(WorldPositionTests, TheExactOffsetPointsFromTheArgumentToThePosition)
{
    const WorldPosition a{6.371e6, 2.5, -3.0};
    const WorldPosition b{6.371e6 - 4.0, 0.5, 1.0};
    const Vector3F64 fromBToA = a.ExactOffsetFrom(b);
    EXPECT_EQ(fromBToA.X, 4.0);
    EXPECT_EQ(fromBToA.Y, 2.0);
    EXPECT_EQ(fromBToA.Z, -4.0);
    const Vector3F64 fromAToB = b.ExactOffsetFrom(a);
    EXPECT_EQ(fromAToB.X, -4.0);
    EXPECT_EQ(fromAToB.Y, -2.0);
    EXPECT_EQ(fromAToB.Z, 4.0);
}

TEST(WorldPositionTests, MinAndMaxTakeEachAxisOnItsOwnAndKeepEveryBit)
{
    // Each axis has its smaller value in the other position, and 300 km + 1/1024 m has no 32-bit value.
    const WorldPosition a{300000.0 + 1.0 / 1024.0, -2.0, 7.5};
    const WorldPosition b{300000.0, 3.0, -1.0e9};
    const WorldPosition low = WorldPosition::Min(a, b);
    const WorldPosition high = WorldPosition::Max(a, b);
    EXPECT_EQ(low, (WorldPosition{300000.0, -2.0, -1.0e9}));
    EXPECT_EQ(high, (WorldPosition{300000.0 + 1.0 / 1024.0, 3.0, 7.5}));
    EXPECT_EQ(WorldPosition::Min(b, a), low);
    EXPECT_EQ(WorldPosition::Max(b, a), high);
}

TEST(WorldPositionTests, TheExactOffsetFromItselfIsZero)
{
    const WorldPosition distant{1.0e9 + 0.001, -6.371e6, 3.0e8};
    const Vector3F64 zero = distant.ExactOffsetFrom(distant);
    EXPECT_EQ(zero.X, 0.0);
    EXPECT_EQ(zero.Y, 0.0);
    EXPECT_EQ(zero.Z, 0.0);
}

namespace
{
// The position `meters` along axis `axis` (0 X, 1 Y, 2 Z), 0 on the other axes.
WorldPosition OnAxis(int axis, double meters)
{
    return WorldPosition{axis == 0 ? meters : 0.0, axis == 1 ? meters : 0.0, axis == 2 ? meters : 0.0};
}
} // namespace

TEST(WorldPositionTests, TheFrameAnchorIsZeroOnTheBoundAndASectorOriginPastItOnEachAxisAndSign)
{
    using GameEngine::Mathematics::kNearOriginFrameMeters;
    const double past = kNearOriginFrameMeters + 0.0001;
    for (int axis = 0; axis < 3; ++axis)
    {
        for (const double sign : {1.0, -1.0})
        {
            const WorldPosition inside = OnAxis(axis, sign * kNearOriginFrameMeters).FrameAnchor();
            const WorldPosition outside = OnAxis(axis, sign * past).FrameAnchor();
            EXPECT_EQ(inside, WorldPosition{}) << "axis " << axis << " sign " << sign;
            EXPECT_EQ(outside, OnAxis(axis, sign * kNearOriginFrameMeters)) << "axis " << axis << " sign " << sign;
        }
    }
}

TEST(WorldPositionTests, TheFrameAnchorDecidesEachAxisAlone)
{
    const WorldPosition onXPastZ{16384.0, 5.0, 16384.5};
    EXPECT_EQ(onXPastZ.FrameAnchor(), (WorldPosition{0.0, 0.0, 16384.0}));
}

TEST(WorldPositionTests, AFarPointTakesTheSectorOriginThatToSectorGives)
{
    const WorldPosition far{300000.012, 2.0, 299999.987};
    EXPECT_EQ(far.FrameAnchor(), (WorldPosition{300032.0, 0.0, 300032.0}));
    Vector3Int sector;
    Vector3 local;
    far.ToSector(sector, local);
    EXPECT_EQ(far.FrameAnchor().X, static_cast<double>(sector.x) * kWorldSectorSize);
    EXPECT_EQ(far.FrameAnchor().Z, static_cast<double>(sector.z) * kWorldSectorSize);
}

TEST(WorldPositionTests, InsideTheBandTheFrameValueHasTheBitsOfTheNarrowingToTheOrigin)
{
    const WorldPosition points[] = {{1000.1, -700.7, 16383.999}, {-16384.0, 0.3, 522.3}, {10.3, 2.0, -7.7}};
    for (const WorldPosition& p : points)
    {
        const Vector3 frame = p - p.FrameAnchor();
        const Vector3 narrowed = p - WorldPosition{};
        EXPECT_EQ(std::memcmp(&frame, &narrowed, sizeof(Vector3)), 0);
    }
}

TEST(WorldPositionTests, TheSectorOriginPatternCoordinateIsZeroInSectorZero)
{
    EXPECT_EQ(GameEngine::Mathematics::SectorOriginPatternCoordinate(0, 0.37), 0.0f);
    EXPECT_EQ(GameEngine::Mathematics::SectorOriginPatternCoordinate(0, 1.0 / 16384.0), 0.0f);
}

TEST(WorldPositionTests, APointKeepsItsPatternCoordinateInItsOwnSector)
{
    constexpr double kTilesPerMeter = 1.0 / 7.3;
    for (const int32_t sector : kFarSectors)
    {
        const double relative = 211.625;
        const double world = static_cast<double>(sector) * kWorldSectorSize + relative;
        const double composed =
            relative * kTilesPerMeter + GameEngine::Mathematics::SectorOriginPatternCoordinate(sector, kTilesPerMeter);
        const double distance = std::fmod(std::fabs(composed - world * kTilesPerMeter), 1.0);
        EXPECT_LT(std::min(distance, 1.0 - distance), 1e-6) << sector;
    }
}

TEST(WorldPositionTests, LerpGivesTheEndsAtZeroAndOneAndThePointBetweenAtAFraction)
{
    const WorldPosition from{1.0e9, -6.371e6, 2.0};
    const WorldPosition to{1.0e9 + 4.0, -6.371e6 - 2.0, 6.0};
    EXPECT_EQ(WorldPosition::Lerp(from, to, 0.0f), from);
    EXPECT_EQ(WorldPosition::Lerp(from, to, 1.0f), to);
    EXPECT_EQ(WorldPosition::Lerp(from, to, 0.25f), (WorldPosition{1.0e9 + 1.0, -6.371e6 - 0.5, 3.0}));
}
