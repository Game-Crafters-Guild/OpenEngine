#pragma once

#include "Mathematics/Avx2Float8.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include <immintrin.h>

namespace GameEngine::Mathematics::Float8Detail
{

/// Eight unsigned 32-bit lanes in one AVX2 register: Uint32x8 on a build with AVX2. Each operation has
/// the bits of the same ScalarUint32x8 operation. Use Uint32x8; name this type only to compare the two
/// implementations.
class Avx2Uint32x8
{
public:
    static constexpr std::size_t kLaneCount = Avx2Float8::kLaneCount;

    /// All lanes 0.
    Avx2Uint32x8() = default;

    /// `value` in every lane.
    static Avx2Uint32x8 Broadcast(std::uint32_t value)
    {
        return Avx2Uint32x8(_mm256_set1_epi32(static_cast<int>(value)));
    }

    /// Lane i is `values[i]`. No alignment is necessary.
    static Avx2Uint32x8 Load(std::span<const std::uint32_t, kLaneCount> values)
    {
        return Avx2Uint32x8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(values.data())));
    }

    /// The integer of each lane of `whole`. Each lane must be a whole number in [0, 2^31).
    static Avx2Uint32x8 FromWhole(Avx2Float8 whole)
    {
        return Avx2Uint32x8(_mm256_cvttps_epi32(whole.m_Lanes));
    }

    /// The float lanes that have the bit patterns of these lanes.
    Avx2Float8 AsFloatBits() const
    {
        return Avx2Float8(_mm256_castsi256_ps(m_Lanes));
    }

    /// The unsigned comparison in each lane.
    Avx2Float8::Mask operator<(Avx2Uint32x8 other) const
    {
        // AVX2 compares signed lanes only: the flipped top bit puts unsigned values in signed order.
        const __m256i topBit = _mm256_set1_epi32(std::numeric_limits<std::int32_t>::min());
        const __m256i less =
            _mm256_cmpgt_epi32(_mm256_xor_si256(other.m_Lanes, topBit), _mm256_xor_si256(m_Lanes, topBit));
        return Avx2Float8::Mask(_mm256_castsi256_ps(less));
    }

    /// Each lane shifted right by `bits`, which is below 32. Zeros enter at the top.
    Avx2Uint32x8 operator>>(int bits) const
    {
        return Avx2Uint32x8(_mm256_srli_epi32(m_Lanes, bits));
    }

    /// The sum of each lane, modulo 2^32.
    friend Avx2Uint32x8 operator+(Avx2Uint32x8 a, Avx2Uint32x8 b)
    {
        return Avx2Uint32x8(_mm256_add_epi32(a.m_Lanes, b.m_Lanes));
    }

    /// The product of each lane, modulo 2^32.
    friend Avx2Uint32x8 operator*(Avx2Uint32x8 a, Avx2Uint32x8 b)
    {
        return Avx2Uint32x8(_mm256_mullo_epi32(a.m_Lanes, b.m_Lanes));
    }

    friend Avx2Uint32x8 operator&(Avx2Uint32x8 a, Avx2Uint32x8 b)
    {
        return Avx2Uint32x8(_mm256_and_si256(a.m_Lanes, b.m_Lanes));
    }

    friend Avx2Uint32x8 operator^(Avx2Uint32x8 a, Avx2Uint32x8 b)
    {
        return Avx2Uint32x8(_mm256_xor_si256(a.m_Lanes, b.m_Lanes));
    }

private:
    explicit Avx2Uint32x8(__m256i lanes)
        : m_Lanes(lanes)
    {
    }

    __m256i m_Lanes = _mm256_setzero_si256();
};

} // namespace GameEngine::Mathematics::Float8Detail
