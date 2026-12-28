#include "UI/TypeAhead.h"

#include "Input/KeyCodes.h"

#include <algorithm>

namespace GameEngine::UI
{
namespace
{
bool IsLetter(int key)
{
    return key >= Input::kKeyCode_A && key <= Input::kKeyCode_Z;
}

bool IsDigit(int key)
{
    return key >= Input::kKeyCode_0 && key <= Input::kKeyCode_9;
}

// The code of a letter or a digit is its ASCII code, for a letter that of the capital.
bool StartsWith(const char* label, int key)
{
    const char first = label ? label[0] : '\0';
    return (first >= 'a' && first <= 'z' ? first - 'a' + 'A' : first) == key;
}
} // namespace

std::optional<int> TypeAhead::Find(int printedKey, int itemCount, int selected, LabelAt labelAt, Clock::time_point now)
{
    if (itemCount <= 0 || !(IsLetter(printedKey) || IsDigit(printedKey)))
        return std::nullopt;

    const bool wantsNext = m_LastKey == printedKey && now - m_LastKeyTime <= kRepeatWindow;
    m_LastKey = printedKey;
    m_LastKeyTime = now;

    const int first = wantsNext ? std::max(selected + 1, 0) : 0;
    for (int step = 0; step < itemCount; ++step)
    {
        const int index = (first + step) % itemCount;
        if (StartsWith(labelAt(index), printedKey))
            return index;
    }
    return std::nullopt;
}
} // namespace GameEngine::UI
