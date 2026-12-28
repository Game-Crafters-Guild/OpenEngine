#include "KeyTexts.h"

#include "Platform/KeyStroke.h"

#include <GLFW/glfw3.h>

#include <string_view>

namespace GameEngine::Platform
{

bool KeyTexts::Follow(int place, FunctionRef<const char*(int place)> textAt)
{
    const auto textOf = [&textAt](int key) -> std::string_view
    {
        const char* const text = LayoutPrintsKey(key) ? textAt(key) : nullptr;
        return text ? text : "";
    };
    const bool isFirst = m_Texts.empty();
    if (!isFirst && (!LayoutPrintsKey(place) || m_Texts[place] == textOf(place)))
        return false;
    m_Texts.resize(GLFW_KEY_WORLD_2 + 1);
    for (int key = 0; key <= GLFW_KEY_WORLD_2; ++key)
        m_Texts[key] = textOf(key);
    return !isFirst;
}

} // namespace GameEngine::Platform
