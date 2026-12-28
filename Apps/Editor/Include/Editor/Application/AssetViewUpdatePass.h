#pragma once

#include "UI/UIElement.h"

#include <algorithm>
#include <memory>
#include <vector>

namespace GameEngine::Editor
{
/// Updates each stored `View` once, then `docked` (the docking tree's view, or null) when no stored panel is it.
/// Asks the heap for nothing. `View` is a parameter so that a test can count updates without a device.
template <class View>
void UpdateAssetViewsOnce(const std::vector<std::unique_ptr<UIElement>>& panels, View* docked, float deltaSeconds)
{
    for (const std::unique_ptr<UIElement>& panel : panels)
    {
        if (auto* view = dynamic_cast<View*>(panel.get()))
            view->Update(deltaSeconds);
    }
    if (!docked)
        return;
    const UIElement* dockedElement = docked;
    const bool stored = std::any_of(panels.begin(), panels.end(),
                                    [dockedElement](const std::unique_ptr<UIElement>& panel)
                                    { return panel.get() == dockedElement; });
    if (!stored)
        docked->Update(deltaSeconds);
}
} // namespace GameEngine::Editor
