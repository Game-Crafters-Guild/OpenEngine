#pragma once

#include "Types/Types.h"

#include <bit>
#include <cassert>
#include <utility>
#include <vector>

namespace GameEngine
{

/// A growable bit set that finds its lowest set bit in time that does not grow with its size.
/// Level 0 holds the bits. Each level above holds one bit per word of the level under it (1 = that
/// word has a set bit), up to one word. A bit at or past GetSize() is always 0.
class HierarchicalBitSet
{
  public:
    /// The result of FindLowestSet when no bit is set.
    static constexpr uint32 kNone = 0xFFFFFFFFu;

    HierarchicalBitSet() { m_Levels.emplace_back(1u, 0ull); }

    /// The number of bits, set or not.
    uint32 GetSize() const { return m_Size; }

    /// The number of set bits.
    uint32 GetSetCount() const { return m_SetCount; }

    /// Whether bit `index` is set. `index` is under GetSize().
    bool IsSet(uint32 index) const
    {
        assert(index < m_Size && "HierarchicalBitSet::IsSet: the index is past the end");
        return (m_Levels[0][index / kBitsPerWord] >> (index % kBitsPerWord) & 1ull) != 0ull;
    }

    /// The lowest set bit, or kNone. Reads one word per level: ceil(log64(size)) words, 4 at 2^24 bits.
    uint32 FindLowestSet() const
    {
        if (m_SetCount == 0u)
            return kNone;
        uint32 index = 0;
        for (size_t level = m_Levels.size(); level-- > 0;)
        {
            const uint64 bits = m_Levels[level][index];
            assert(bits != 0ull && "HierarchicalBitSet: a summary bit names a word with no set bit");
            index = index * kBitsPerWord + static_cast<uint32>(std::countr_zero(bits));
        }
        return index;
    }

    /// Makes room for `size` bits, so that PushBack up to that size does not allocate.
    void Reserve(uint32 size)
    {
        uint32 words = WordsFor(size);
        for (size_t level = 0;; ++level)
        {
            if (level == m_Levels.size())
                AddTopLevel();
            if (m_Levels[level].capacity() < words)
                m_Levels[level].reserve(words);
            if (words == 1u)
                break;
            words = WordsFor(words);
        }
    }

    /// Adds one clear bit at the end. Only every 64th push adds words.
    void PushBack()
    {
        if (WordsFor(m_Size + 1u) > m_Levels[0].size())
            GrowTo(m_Size + 1u);
        ++m_Size;
    }

    /// Removes the run of set bits at the end and returns the new size. Reads one word per 64 bits removed.
    uint32 TrimTrailingSet()
    {
        while (m_Size != 0u)
        {
            const uint32 wordIndex = (m_Size - 1u) / kBitsPerWord;
            uint64& word = m_Levels[0][wordIndex];
            const uint64 clearBits = ~word & LowMask(m_Size - wordIndex * kBitsPerWord);
            // The bits at and under the highest clear bit stay.
            const uint32 kept =
                clearBits == 0ull ? 0u : kBitsPerWord - static_cast<uint32>(std::countl_zero(clearBits));
            const uint64 removed = word & ~LowMask(kept);
            m_SetCount -= static_cast<uint32>(std::popcount(removed));
            word &= LowMask(kept);
            m_Size = wordIndex * kBitsPerWord + kept;
            if (removed != 0ull && word == 0ull)
                ClearSummaryBit(wordIndex);
            if (clearBits != 0ull)
                break;
        }
        return m_Size;
    }

    /// Sets bit `index`, which is clear. Changes at most one word per level.
    void Set(uint32 index)
    {
        assert(!IsSet(index) && "HierarchicalBitSet::Set: the bit is already set");
        uint32 position = index;
        for (std::vector<uint64>& words : m_Levels)
        {
            uint64& word = words[position / kBitsPerWord];
            const bool wasEmpty = word == 0ull;
            word |= 1ull << (position % kBitsPerWord);
            if (!wasEmpty)
                break;
            position /= kBitsPerWord;
        }
        ++m_SetCount;
    }

    /// Clears bit `index`, which is set. Changes at most one word per level.
    void Reset(uint32 index)
    {
        assert(IsSet(index) && "HierarchicalBitSet::Reset: the bit is already clear");
        uint32 position = index;
        for (std::vector<uint64>& words : m_Levels)
        {
            uint64& word = words[position / kBitsPerWord];
            word &= ~(1ull << (position % kBitsPerWord));
            if (word != 0ull)
                break;
            position /= kBitsPerWord;
        }
        --m_SetCount;
    }

    /// Removes every bit; level 0 keeps its storage.
    void Clear()
    {
        m_Levels[0].assign(1u, 0ull);
        m_Levels.resize(1u);
        m_Size = 0;
        m_SetCount = 0;
    }

  private:
    static constexpr uint32 kBitsPerWord = 64u;

    static uint32 WordsFor(uint32 bits) { return bits == 0u ? 1u : (bits - 1u) / kBitsPerWord + 1u; }

    // The low `bits` bits of a word, 0 to 64.
    static uint64 LowMask(uint32 bits) { return bits >= kBitsPerWord ? ~0ull : (1ull << bits) - 1ull; }

    // Clears the summary bit of level-0 word `wordIndex`, which is now zero, and above it while words empty.
    void ClearSummaryBit(uint32 wordIndex)
    {
        uint32 position = wordIndex;
        for (size_t level = 1; level < m_Levels.size(); ++level)
        {
            uint64& word = m_Levels[level][position / kBitsPerWord];
            word &= ~(1ull << (position % kBitsPerWord));
            if (word != 0ull)
                break;
            position /= kBitsPerWord;
        }
    }

    // Adds a level whose bits summarize the words of the current top level.
    void AddTopLevel()
    {
        const std::vector<uint64>& below = m_Levels.back();
        std::vector<uint64> summary(WordsFor(static_cast<uint32>(below.size())), 0ull);
        for (size_t word = 0; word < below.size(); ++word)
            if (below[word] != 0ull)
                summary[word / kBitsPerWord] |= 1ull << (word % kBitsPerWord);
        m_Levels.push_back(std::move(summary));
    }

    // Adds zero words so that `size` bits fit, and a level on top while the top has two words.
    void GrowTo(uint32 size)
    {
        uint32 words = WordsFor(size);
        for (size_t level = 0;; ++level)
        {
            if (level == m_Levels.size())
                AddTopLevel();
            std::vector<uint64>& levelWords = m_Levels[level];
            if (levelWords.size() < words)
                levelWords.resize(words, 0ull);
            if (words == 1u)
                break;
            words = WordsFor(words);
        }
    }

    std::vector<std::vector<uint64>> m_Levels;
    uint32 m_Size = 0;
    uint32 m_SetCount = 0;
};

} // namespace GameEngine
