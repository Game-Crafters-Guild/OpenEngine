#pragma once

#include "Types/FunctionRef.h"

#include <string>
#include <vector>

namespace GameEngine::Platform
{

/// What each key of the user's layout printed when it was read last. A press compares its own key alone, so a change of
/// the layout is found without a message of the system.
class KeyTexts
{
  public:
    /// Reads each key the first time, and again when the key at `place` prints another text than it did.
    /// @param textAt As in PrintedKeyOfLayout.
    /// @return True when it read the keys again.
    bool Follow(int place, FunctionRef<const char*(int place)> textAt);

  private:
    std::vector<std::string> m_Texts; // by place; empty before the first read
};

} // namespace GameEngine::Platform
