#pragma once

#include "UI/Controls/Button.h"

#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace EditorUI
{
class StatusDot;
}
struct ProviderStateView;

/// The prompt bar's provider button: a state dot, the provider, its model and its effort, then a caret. It is
/// wide as its widest text (ProviderButtonWidthTexts), so a choice never moves the row, and shows the
/// first of its texts that fits (ProviderButtonTexts). A layout declares it as <ProviderButton />.
class ProviderButton final : public Button
{
public:
    ProviderButton();

    /// Shows the choice of `providerId` as the settings store it now, and `state`.
    void Show(std::string_view providerId, const ProviderStateView& state);
    /// Once per frame: sizes the button once its text can be measured, and fits the text again
    /// when the button's width moved.
    void Update();
    /// Down opens the menu as Enter and Space do.
    void OnEvent(UIEvent& e) override;
    /// The caret points up while the menu is open (`open`), else down.
    void ShowMenuOpen(bool open);

private:
    /// The width of the dot and the caret beside the label, with their gaps.
    float MarksWidthPx() const;
    void SizeToWidestText();
    void FitText();

    EditorUI::StatusDot* m_Dot = nullptr;
    // The dropdown caret after the label: the button opens a menu.
    UIElement* m_Caret = nullptr;
    // ProviderButtonTexts() of the shown choice, whole first.
    std::vector<std::string> m_Texts;
    // The button width FitText() last fitted the text to.
    float m_FittedWidthPx = -1.0f;
};
} // namespace GameEngine
