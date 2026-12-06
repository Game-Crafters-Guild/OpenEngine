#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

namespace GameEngine
{

/// Reads little-endian unsigned values and byte runs from a span, in order. Every read checks the
/// bounds first and returns false when the span has too few bytes left: use it for untrusted data,
/// such as a packed file's header and index.
class LittleEndianReader
{
public:
    explicit LittleEndianReader(std::span<const std::uint8_t> data) : m_Data(data) {}

    /// Sets `out` to the next `count` bytes and moves past them; false if fewer bytes are left.
    /// `out` points into the span and stays valid while the span's bytes do.
    [[nodiscard]] bool Take(std::size_t count, const std::uint8_t*& out)
    {
        if (count > m_Data.size() - m_Offset)
            return false;
        out = m_Data.data() + m_Offset;
        m_Offset += count;
        return true;
    }

    /// Reads the next `sizeof(T)` bytes as a little-endian unsigned value; false if fewer bytes are left.
    /// `bool` is not accepted: read a byte and check its value.
    template <typename T>
        requires std::unsigned_integral<T> && (!std::same_as<T, bool>)
    [[nodiscard]] bool Read(T& out)
    {
        const std::uint8_t* bytes = nullptr;
        if (!Take(sizeof(T), bytes))
            return false;
        out = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            out |= static_cast<T>(bytes[i]) << (8 * i);
        return true;
    }

    /// The number of bytes read so far.
    std::size_t Offset() const { return m_Offset; }

    /// True when every byte of the span is read.
    bool AtEnd() const { return m_Offset == m_Data.size(); }

private:
    std::span<const std::uint8_t> m_Data;
    std::size_t m_Offset = 0;
};

} // namespace GameEngine
