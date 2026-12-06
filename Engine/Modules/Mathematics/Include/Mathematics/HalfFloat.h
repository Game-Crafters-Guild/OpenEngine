#pragma once

#include <bit>
#include <cstdint>

namespace GameEngine::Mathematics
{

inline constexpr uint16_t kHalfSignMask = 0x8000u;
inline constexpr uint16_t kHalfExponentMask = 0x7C00u;
inline constexpr uint16_t kHalfMantissaMask = 0x03FFu;

/// Exact IEEE-754 binary16 -> binary32. Subnormals stay subnormal-exact,
/// infinities stay infinite and NaN payloads are kept. A caller that wants a
/// different policy for those classes tests the bits against the masks above
/// before calling.
inline float HalfToFloat(uint16_t bits)
{
    constexpr uint32_t kHalfMantissaBits = 10u;
    constexpr uint32_t kFloatMantissaShift = 23u - kHalfMantissaBits;
    constexpr uint32_t kExponentRebias = 127u - 15u;
    constexpr uint32_t kFloatExponentMask = 0x7F800000u;
    constexpr uint32_t kHalfImplicitBit = 1u << kHalfMantissaBits;

    const uint32_t sign = static_cast<uint32_t>(bits & kHalfSignMask) << 16u;
    uint32_t exponent = static_cast<uint32_t>(bits & kHalfExponentMask) >> kHalfMantissaBits;
    uint32_t mantissa = static_cast<uint32_t>(bits & kHalfMantissaMask);

    uint32_t out = sign;
    if (exponent == 0u)
    {
        if (mantissa != 0u)
        {
            // Subnormal: normalize the mantissa into float's wider exponent range.
            exponent = 1u;
            while ((mantissa & kHalfImplicitBit) == 0u)
            {
                mantissa <<= 1u;
                --exponent;
            }
            mantissa &= kHalfMantissaMask;
            out |= ((exponent + kExponentRebias) << 23u) | (mantissa << kFloatMantissaShift);
        }
    }
    else if (exponent == (kHalfExponentMask >> kHalfMantissaBits))
    {
        out |= kFloatExponentMask | (mantissa << kFloatMantissaShift);
    }
    else
    {
        out |= ((exponent + kExponentRebias) << 23u) | (mantissa << kFloatMantissaShift);
    }
    return std::bit_cast<float>(out);
}

/// IEEE-754 binary32 -> binary16, rounded to nearest with ties to even. A value past the largest finite half
/// becomes an infinity, a value under half the smallest subnormal becomes a signed zero, and a NaN becomes a
/// quiet NaN.
inline uint16_t FloatToHalf(float value)
{
    constexpr uint32_t kFloatMantissaBits = 23u;
    constexpr uint32_t kHalfMantissaBits = 10u;
    constexpr uint32_t kDroppedBits = kFloatMantissaBits - kHalfMantissaBits;
    constexpr uint32_t kFloatExponentMask = 0x7F800000u;
    constexpr uint32_t kFloatMantissaMask = 0x007FFFFFu;
    constexpr int32_t kExponentRebias = 127 - 15;
    constexpr uint16_t kHalfQuietNaN = 0x7E00u;

    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const auto sign = static_cast<uint16_t>((bits >> 16u) & kHalfSignMask);
    const uint32_t exponentBits = bits & kFloatExponentMask;
    uint32_t mantissa = bits & kFloatMantissaMask;
    if (exponentBits == kFloatExponentMask)
        return static_cast<uint16_t>(sign | (mantissa != 0u ? kHalfQuietNaN : kHalfExponentMask));

    const int32_t exponent = static_cast<int32_t>(exponentBits >> kFloatMantissaBits) - kExponentRebias;
    uint32_t shift = kDroppedBits;
    if (exponent <= 0)
    {
        // A subnormal half: the implicit bit joins the mantissa, which moves right by the exponent's deficit.
        if (exponent < -static_cast<int32_t>(kHalfMantissaBits))
            return sign;
        mantissa |= 1u << kFloatMantissaBits;
        shift += static_cast<uint32_t>(1 - exponent);
    }
    const uint32_t halfway = 1u << (shift - 1u);
    const uint32_t remainder = mantissa & ((1u << shift) - 1u);
    uint32_t half = mantissa >> shift;
    if (exponent > 0)
        half |= static_cast<uint32_t>(exponent) << kHalfMantissaBits;
    // A carry out of the mantissa raises the exponent; a carry out of the largest exponent gives infinity.
    if (remainder > halfway || (remainder == halfway && (half & 1u) != 0u))
        ++half;
    if (half >= kHalfExponentMask)
        return static_cast<uint16_t>(sign | kHalfExponentMask);
    return static_cast<uint16_t>(sign | half);
}

} // namespace GameEngine::Mathematics
