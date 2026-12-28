#pragma once

// Searches of an element tree that the Editor tests share. Each search is depth first and starts at the element it
// gets: an element comes before its children, and a child and its tree before the next child.

#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <string>
#include <string_view>
#include <vector>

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

// Appends each element of type T in the tree of `element` to `found`, in search order.
template <typename T>
void CollectAll(GameEngine::UIElement& element, std::vector<T*>& found)
{
    if (auto* match = dynamic_cast<T*>(&element))
        found.push_back(match);
    for (const auto& child : element.GetChildren())
        CollectAll<T>(*child, found);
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

// The row holding the first label in the tree of `element` whose text is `text`, or null.
// Steps past an enclosing `inspector-label-cell` wrapper when present.
inline GameEngine::UIElement* FindLabelRow(GameEngine::UIElement& element, std::string_view text)
{
    GameEngine::Label* label = FindLabel(element, text);
    if (!label)
        return nullptr;
    GameEngine::UIElement* parent = label->GetParent();
    return (parent && parent->HasClass("inspector-label-cell")) ? parent->GetParent() : parent;
}

// Appends the text of each label in the tree of `element` to `texts`, in search order.
inline void CollectLabelTexts(const GameEngine::UIElement& element, std::vector<std::string>& texts)
{
    if (const auto* label = dynamic_cast<const GameEngine::Label*>(&element))
        texts.push_back(label->GetText());
    for (const auto& child : element.GetChildren())
        CollectLabelTexts(*child, texts);
}

} // namespace EditorTesting
