#include "Editor/Settings/SettingsRowVisibility.h"

#include "UI/UIElement.h"

namespace GameEngine::Editor
{

void SettingsRowVisibility::Track(UIElement* element, std::function<bool()> isVisible)
{
    if (!element || !isVisible)
        return;
    m_Rows.emplace_back(element, std::move(isVisible));
    // Set at once, so a hidden row never shows before the first poll.
    if (!m_Rows.back().second())
        element->AddClass("hidden");
}

void SettingsRowVisibility::Apply() const
{
    for (const auto& [element, isVisible] : m_Rows)
    {
        const bool hidden = !isVisible();
        if (hidden == element->HasClass("hidden"))
            continue;
        if (hidden)
            element->AddClass("hidden");
        else
            element->RemoveClass("hidden");
    }
}

} // namespace GameEngine::Editor
