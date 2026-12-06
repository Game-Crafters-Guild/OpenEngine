#pragma once

// Helpers that the UI suites share to build element trees by hand.

#include "UI/UIElement.h"

#include <memory>

namespace GameEngine::UITesting
{

// Adds the child to the parent and returns it, so that a test can keep a pointer to the element it added.
inline UIElement* AddChildAndGet(UIElement& parent, std::unique_ptr<UIElement> child)
{
    UIElement* raw = child.get();
    parent.AddChild(std::move(child));
    return raw;
}

} // namespace GameEngine::UITesting
