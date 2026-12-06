#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace GameEngine
{

/// Appends little-endian unsigned values to a byte vector: the write side of LittleEndianReader.
/// The vector must stay alive while the writer does.
class LittleEndianWriter
{
public:
    explicit LittleEndianWriter(std::vector<std::uint8_t>& out) : m_Out(out) {}

    /// Appends `value` as sizeof(T) bytes, low byte first. Name T at the call, as in Write<std::uint64_t>(size):
    /// T is not deduced, so a size_t value has one width on every platform. `bool` is not accepted: write a byte.
    template <typename T>
        requires std::unsigned_integral<T> && (!std::same_as<T, bool>)
    void Write(std::type_identity_t<T> value)
    {
        for (std::size_t i = 0; i < sizeof(T); ++i)
            m_Out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }

private:
    std::vector<std::uint8_t>& m_Out;
};

} // namespace GameEngine
