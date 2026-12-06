#pragma once

#include "Mathematics/Interpolation.h"
#include "Types/Fnv1a.h"

#include <cstdint>

namespace GameEngine::ForestBench
{

/// A stream of random draws for the forest content. The draw at `index` of stream `stream` under `seed`
/// is Hashing::UnitDraw(seed, stream, 0, index), the same value on every platform and toolchain.
/// Each call takes the next draw: sequence the calls in statements, never as two arguments of one call.
class ForestRandom
{
  public:
    ForestRandom(std::uint64_t seed, std::uint64_t stream) : m_Seed(seed), m_Stream(stream) {}

    /// The next draw in [0, 1).
    float Next() { return Hashing::UnitDraw(m_Seed, m_Stream, 0, m_Index++); }

    /// The next draw in [low, high).
    float Range(float low, float high) { return Math::Lerp(low, high, Next()); }

  private:
    std::uint64_t m_Seed;
    std::uint64_t m_Stream;
    std::uint64_t m_Index = 0;
};

} // namespace GameEngine::ForestBench
