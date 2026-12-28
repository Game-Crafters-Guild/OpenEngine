#include "Mathematics/ScalarUint32x8.h"
#include "Mathematics/Uint32x8.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Mathematics = GameEngine::Mathematics;
using Mathematics::Float8;
using Mathematics::Uint32x8;
using Mathematics::Float8Detail::ScalarFloat8;
using Mathematics::Float8Detail::ScalarUint32x8;

namespace
{
constexpr std::size_t kLanes = Uint32x8::kLaneCount;
using Lanes = std::array<std::uint32_t, kLanes>;

// The values where a carry, a sign bit or a shift can go wrong, then random ones.
std::vector<std::uint32_t> Operands()
{
    std::vector<std::uint32_t> values = {0u,          1u,          2u,          3u,          255u,        256u,
                                         0x7fffffffu, 0x80000000u, 0x80000001u, 0xffffffffu, 0xfffffffeu, 0x55555555u,
                                         0x55555556u, 0xaaaaaaaau, 0xaaaaaaabu, 0x00010000u};
    std::uint32_t state = 2274u;
    while (values.size() < 4096u)
    {
        state = state * 1664525u + 1013904223u;
        values.push_back(state);
    }
    return values;
}

template <typename Unsigned>
Lanes Stored(Unsigned value)
{
    std::array<float, kLanes> floats{};
    value.AsFloatBits().Store(floats);
    return std::bit_cast<Lanes>(floats);
}

// The lanes of each operation of Unsigned that differ from the operation on one std::uint32_t.
template <typename Floats, typename Unsigned>
std::uint32_t LanesThatDifferFromScalar()
{
    const std::vector<std::uint32_t> values = Operands();
    const Floats one = Floats::Broadcast(1.0f);
    const Floats zero = Floats::Broadcast(0.0f);
    std::uint32_t mismatches = 0;
    for (std::size_t first = 0; first + kLanes <= values.size(); first += kLanes)
    {
        // The second operand is taken three lanes at a time, so every pair of kinds meets.
        Lanes a{}, b{};
        for (std::size_t lane = 0; lane < kLanes; ++lane)
        {
            a[lane] = values[first + lane];
            b[lane] = values[(first + lane * 3u + 1u) % values.size()];
        }
        const Unsigned la = Unsigned::Load(a);
        const Unsigned lb = Unsigned::Load(b);
        const Lanes loaded = Stored(la), broadcast = Stored(Unsigned::Broadcast(a[0])),
                    sum = Stored(la + lb), product = Stored(la * lb), both = Stored(la & lb),
                    either = Stored(la ^ lb), shifted = Stored(la >> 15);
        std::array<float, kLanes> less{}, lessThanItself{};
        Floats::Select(la < lb, one, zero).Store(less);
        Floats::Select(la < la, one, zero).Store(lessThanItself);
        for (std::size_t lane = 0; lane < kLanes; ++lane)
        {
            mismatches += loaded[lane] == a[lane] ? 0u : 1u;
            mismatches += broadcast[lane] == a[0] ? 0u : 1u;
            mismatches += sum[lane] == a[lane] + b[lane] ? 0u : 1u;
            mismatches += product[lane] == a[lane] * b[lane] ? 0u : 1u;
            mismatches += both[lane] == (a[lane] & b[lane]) ? 0u : 1u;
            mismatches += either[lane] == (a[lane] ^ b[lane]) ? 0u : 1u;
            mismatches += shifted[lane] == a[lane] >> 15 ? 0u : 1u;
            mismatches += (less[lane] == 1.0f) == (a[lane] < b[lane]) ? 0u : 1u;
            mismatches += lessThanItself[lane] == 0.0f ? 0u : 1u;
        }
    }
    return mismatches;
}

// The lanes of FromWhole that differ from the integer, over whole numbers to the end of its range.
template <typename Floats, typename Unsigned>
std::uint32_t FromWholeMismatches()
{
    constexpr std::array<float, kLanes> kWhole = {0.0f,     1.0f,        255.0f,      256.0f,
                                                  65537.0f, 16777215.0f, 16777216.0f, 2147483520.0f};
    constexpr Lanes kExpected = {0u, 1u, 255u, 256u, 65537u, 16777215u, 16777216u, 2147483520u};
    const Lanes converted = Stored(Unsigned::FromWhole(Floats::Load(kWhole)));
    std::uint32_t mismatches = 0;
    for (std::size_t lane = 0; lane < kLanes; ++lane)
        mismatches += converted[lane] == kExpected[lane] ? 0u : 1u;
    return mismatches;
}
} // namespace

TEST(Uint32x8, EveryLaneOfADefaultUint32x8IsZero)
{
    EXPECT_EQ(Stored(Uint32x8{}), Lanes{});
}

// Uint32x8 is the AVX2 form on a build with AVX2; the scalar form is compiled and checked on every build.
TEST(Uint32x8, EachOperationHasTheResultOfTheScalarOperationInEachLane)
{
    EXPECT_EQ((LanesThatDifferFromScalar<Float8, Uint32x8>()), 0u);
    EXPECT_EQ((LanesThatDifferFromScalar<ScalarFloat8, ScalarUint32x8>()), 0u);
}

TEST(Uint32x8, AWholeFloatConvertsToItsInteger)
{
    EXPECT_EQ((FromWholeMismatches<Float8, Uint32x8>()), 0u);
    EXPECT_EQ((FromWholeMismatches<ScalarFloat8, ScalarUint32x8>()), 0u);
}
