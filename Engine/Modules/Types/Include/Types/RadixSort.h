#pragma once

#include "Types/Types.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <span>
#include <utility>

namespace GameEngine
{

/// A sort key and the index of the thing that it orders.
struct KeyedIndex
{
    uint32 Key = 0;
    uint32 Index = 0;

    bool operator==(const KeyedIndex&) const = default;
};

/// The key that orders floats as unsigned integers, lowest first; its complement orders them highest first. -0 and
/// +0 have one key. A NaN sorts past the infinity of its sign.
constexpr uint32 FloatSortKey(float value)
{
    constexpr uint32 kSignBit = 0x80000000u;
    const uint32 bits = std::bit_cast<uint32>(value);
    if (bits == kSignBit)
        return kSignBit;
    return (bits & kSignBit) != 0u ? ~bits : bits | kSignBit;
}

namespace RadixSortDetail
{
inline constexpr uint32 kDigits = 4;
inline constexpr uint32 kDigitBits = 8;
inline constexpr uint32 kBuckets = 1u << kDigitBits;
// Up to this many entries, an insertion sort costs less than counting the digits.
inline constexpr std::size_t kInsertionSortCount = 64;

constexpr uint32 DigitOf(uint32 key, uint32 digit)
{
    return (key >> (digit * kDigitBits)) & (kBuckets - 1u);
}

inline void InsertionSort(std::span<KeyedIndex> entries)
{
    for (std::size_t next = 1; next < entries.size(); ++next)
    {
        const KeyedIndex entry = entries[next];
        std::size_t place = next;
        for (; place > 0 && entries[place - 1].Key > entry.Key; --place)
            entries[place] = entries[place - 1];
        entries[place] = entry;
    }
}
} // namespace RadixSortDetail

/// Sorts `entries` by Key, lowest first. Entries with one key keep their order. `scratch` has room for as many
/// entries and loses its content. Allocates nothing.
inline void RadixSort(std::span<KeyedIndex> entries, std::span<KeyedIndex> scratch)
{
    using namespace RadixSortDetail;
    assert(scratch.size() >= entries.size());
    if (entries.size() <= kInsertionSortCount)
    {
        InsertionSort(entries);
        return;
    }
    std::array<std::array<uint32, kBuckets>, kDigits> places{};
    for (const KeyedIndex& entry : entries)
        for (uint32 digit = 0; digit < kDigits; ++digit)
            ++places[digit][DigitOf(entry.Key, digit)];
    std::span<KeyedIndex> from = entries;
    std::span<KeyedIndex> to = scratch.first(entries.size());
    for (uint32 digit = 0; digit < kDigits; ++digit)
    {
        std::array<uint32, kBuckets>& place = places[digit];
        // A digit that every entry shares moves nothing.
        if (place[DigitOf(from.front().Key, digit)] == from.size())
            continue;
        uint32 first = 0;
        for (uint32& bucket : place)
        {
            const uint32 count = bucket;
            bucket = first;
            first += count;
        }
        for (const KeyedIndex& entry : from)
            to[place[DigitOf(entry.Key, digit)]++] = entry;
        std::swap(from, to);
    }
    if (from.data() != entries.data())
        std::copy(from.begin(), from.end(), entries.begin());
}

} // namespace GameEngine
