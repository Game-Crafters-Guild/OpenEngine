#pragma once

#include "Platform/KeyStroke.h"

#include <vector>

namespace GameEngine::UI
{
/// Which code the controls of one UIManager hear for a key: the key that the layout prints while Ctrl or Command is
/// held (Input::ShortcutKey), else the key's place.
class HeardKeyCodes
{
  public:
    /// The code for one key event. A repeat and a release have the code of the press, also when the modifier went up
    /// first, so a control that saw a key go down sees the same key come up.
    /// @param action Input::kKeyActionPress, kKeyActionRepeat or kKeyActionRelease.
    int Hear(const Platform::KeyStroke& key, int action, int mods);

  private:
    // The held keys whose press was heard as another key than their place. Empty on a US layout.
    std::vector<Platform::KeyStroke> m_HeardAsPrinted;
};
} // namespace GameEngine::UI
