#include "UI/HeardKeyCodes.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"

#include <algorithm>

namespace GameEngine::UI
{
int HeardKeyCodes::Hear(const Platform::KeyStroke& key, int action, int mods)
{
    const auto itHeld = std::find_if(m_HeardAsPrinted.begin(), m_HeardAsPrinted.end(),
                                     [&key](const Platform::KeyStroke& held) { return held.Place == key.Place; });
    if (action == Input::kKeyActionRepeat)
        return itHeld != m_HeardAsPrinted.end() ? itHeld->Printed : key.Place;

    const bool isPress = action == Input::kKeyActionPress;
    int code = isPress ? Input::ShortcutKey(key, mods) : key.Place;
    if (itHeld != m_HeardAsPrinted.end())
    {
        if (!isPress)
            code = itHeld->Printed;
        m_HeardAsPrinted.erase(itHeld);
    }
    if (isPress && code != key.Place)
        m_HeardAsPrinted.push_back(key);
    return code;
}
} // namespace GameEngine::UI
