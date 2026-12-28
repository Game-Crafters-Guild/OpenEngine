#pragma once

#include "Mathematics/ScalarFloat8.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

namespace GameEngine::Mathematics::Float8Detail
{

/// Eight unsigned 32-bit lanes as eight plain integers: Uint32x8 on a build without AVX2, and the
/// reference that Avx2Uint32x8 must match. Each operation is the scalar operation in each lane. Use
/// Uint32x8; name this type only to compare the two implementations.
class ScalarUint32x8
{
public:
    static constexpr std::size_t kLaneCount = ScalarFloat8::kLaneCount;

    /// All lanes 0.
    ScalarUint32x8() = default;

    /// `value` in every lane.
    static ScalarUint32x8 Broadcast(std::uint32_t value)
    {
        ScalarUint32x8 result;
        result.m_Lanes.fill(value);
        return result;
    }

    /// Lane i is `values[i]`. No alignment is necessary.
    static ScalarUint32x8 Load(std::span<const std::uint32_t, kLaneCount> values)
    {
        ScalarUint32x8 result;
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            result.m_Lanes[lane] = values[lane];
        return result;
    }

    /// The integer of each lane of `whole`. Each lane must be a whole number in [0, 2^31).
    static ScalarUint32x8 FromWhole(ScalarFloat8 whole)
    {
        ScalarUint32x8 result;
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            result.m_Lanes[lane] = static_cast<std::uint32_t>(whole.m_Lanes[lane]);
        return result;
    }

    /// The float lanes that have the bit patterns of these lanes.
    ScalarFloat8 AsFloatBits() const
    {
        ScalarFloat8 result;
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            result.m_Lanes[lane] = std::bit_cast<float>(m_Lanes[lane]);
        return result;
    }

    /// The unsigned comparison in each lane.
    ScalarFloat8::Mask operator<(ScalarUint32x8 other) const
    {
        ScalarFloat8::Mask result;
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            result.m_Lanes[lane] = m_Lanes[lane] < other.m_Lanes[lane];
        return result;
    }

    /// Each lane shifted right by `bits`, which is below 32. Zeros enter at the top.
    ScalarUint32x8 operator>>(int bits) const
    {
        ScalarUint32x8 result;
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            result.m_Lanes[lane] = m_Lanes[lane] >> bits;
        return result;
    }

    /// The sum of each lane, modulo 2^32.
    friend ScalarUint32x8 operator+(ScalarUint32x8 a, ScalarUint32x8 b)
    {
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            a.m_Lanes[lane] += b.m_Lanes[lane];
        return a;
    }

    /// The product of each lane, modulo 2^32.
    friend ScalarUint32x8 operator*(ScalarUint32x8 a, ScalarUint32x8 b)
    {
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            a.m_Lanes[lane] *= b.m_Lanes[lane];
        return a;
    }

    friend ScalarUint32x8 operator&(ScalarUint32x8 a, ScalarUint32x8 b)
    {
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            a.m_Lanes[lane] &= b.m_Lanes[lane];
        return a;
    }

    friend ScalarUint32x8 operator^(ScalarUint32x8 a, ScalarUint32x8 b)
    {
        for (std::size_t lane = 0; lane < kLaneCount; ++lane)
            a.m_Lanes[lane] ^= b.m_Lanes[lane];
        return a;
    }

private:
    std::array<std::uint32_t, kLaneCount> m_Lanes{};
};

} // namespace GameEngine::Mathematics::Float8Detail
