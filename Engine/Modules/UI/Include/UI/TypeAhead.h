#pragma once

#include "Types/FunctionRef.h"

#include <chrono>
#include <optional>

namespace GameEngine::UI
{
/// Finds an item of a list or a tree by the first character of its label. A key gives the first match, and the same key
/// again within kRepeatWindow gives the next one.
class TypeAhead
{
  public:
    using Clock = std::chrono::steady_clock;
    /// The label of the item at an index, in UTF-8. It may be null.
    using LabelAt = FunctionRef<const char*(int index)>;

    static constexpr std::chrono::milliseconds kRepeatWindow{750};

    /// The item that a key asks for.
    /// @param printedKey UIEvent::PrintedKey. Only a letter and a digit find an item. A key without a Latin letter, such
    ///                   as a Russian one, counts as the letter of its place.
    /// @param selected   The selected index, or -1. The next match comes after it.
    /// @param now        The time of the key.
    std::optional<int> Find(int printedKey, int itemCount, int selected, LabelAt labelAt, Clock::time_point now);

    /// Forgets the last key, so the same key gives the first match again. For a change of the items.
    void Reset() { m_LastKey.reset(); }

  private:
    std::optional<int> m_LastKey;
    Clock::time_point m_LastKeyTime{};
};
} // namespace GameEngine::UI
