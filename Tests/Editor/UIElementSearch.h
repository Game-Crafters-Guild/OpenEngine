#pragma once

// Searches of an element tree that the Editor tests share. Each search is depth first and starts at the element it
// gets: an element comes before its children, and a child and its tree before the next child.

#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <string_view>

namespace EditorTesting
{

// The first element of type T in the tree of `element`, or null.
template <typename T>
T* FindFirst(GameEngine::UIElement& element)
{
    if (auto* found = dynamic_cast<T*>(&element))
        return found;
    for (const auto& child : element.GetChildren())
        if (T* found = FindFirst<T>(*child))
            return found;
    return nullptr;
}

// The first label in the tree of `element` whose text is `text`, or null.
inline GameEngine::Label* FindLabel(GameEngine::UIElement& element, std::string_view text)
{
    if (auto* label = dynamic_cast<GameEngine::Label*>(&element); label && label->GetText() == text)
        return label;
    for (const auto& child : element.GetChildren())
        if (GameEngine::Label* found = FindLabel(*child, text))
            return found;
    return nullptr;
}

} // namespace EditorTesting
