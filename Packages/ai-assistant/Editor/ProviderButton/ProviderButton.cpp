#include "ProviderButton/ProviderButton.h"

#include "ProviderButton/ProviderButtonState.h"

#include "Input/KeyCodes.h"
#include "UI/Controls/StatusDot.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleProperties.h"
#include "UI/UIEvents.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace GameEngine
{
namespace
{
constexpr const char* kStyleAssetPath = "Editor/UI/controls/ProviderButton/ProviderButton.css";
constexpr const char* kPackageAlias = "ai-assistant";
// The caret's state classes: the theme draws the closed one, ProviderButton.css the open one.
constexpr const char* kClosedCaretClass = "dropdown-chevron";
constexpr const char* kOpenCaretClass = "provider-button-caret-open";
// A width or a fit that moves less than this is left alone, so a stable bar costs no layout.
constexpr float kWidthEpsilonPx = 0.25f;

// The width a mark beside the label takes, from its stylesheet: a width read back from the layout would
// feed the fit of the text that the same layout shares out.
float StyledWidthPx(const UIElement& mark)
{
    const auto& layout = mark.GetResolvedStyle().Layout;
    const float width = layout.Width.IsPx() ? layout.Width.Value : 0.0f;
    return width + layout.Margin.Left + layout.Margin.Right;
}

auto s_ProviderButtonRegistration = UIRegistration::RegisterWithFactory<ProviderButton>(
    "ProviderButton", []() { return std::make_unique<ProviderButton>(); });
} // namespace

ProviderButton::ProviderButton()
{
    AddClass("provider-button");
    RequestSubtreeStyleAssetPath(kStyleAssetPath, kPackageAlias);
    auto dot = std::make_unique<EditorUI::StatusDot>();
    dot->AddClass("provider-button-dot");
    m_Dot = dot.get();
    InsertChild(0, std::move(dot));
    // The label is the button's own; it stays on one line and is cut at its end.
    for (const auto& child : GetChildren())
        if (child->HasClass("button-text"))
            child->AddClass("provider-button-label");
    // The caret of a dropdown, which the editor's theme draws (.dropdown-chevron), as the mode control has.
    auto caret = std::make_unique<UIElement>();
    caret->AddClass(kClosedCaretClass);
    caret->AddClass("provider-button-caret");
    m_Caret = caret.get();
    AddChild(std::move(caret));
}

void ProviderButton::Show(std::string_view providerId, const ProviderStateView& state)
{
    m_Texts = ProviderButtonTexts(providerId);
    m_Dot->SetState(state.Dot);
    SetTooltip(ProviderTooltipChoice(providerId) + "\n" + state.Sentence);
    SizeToWidestText();
    FitText();
}

void ProviderButton::Update()
{
    // The text is measured once the button has been laid out as text.
    if (!Style().Get(Style::Width))
        SizeToWidestText();
    else if (std::fabs(GetLayoutWidth() - m_FittedWidthPx) > kWidthEpsilonPx)
        FitText();
}

void ProviderButton::OnEvent(UIEvent& e)
{
    if (e.Id == kEventKeyDown && e.Key == Input::kKeyCode_Down && e.Mods == 0)
    {
        TriggerClick();
        e.Stop();
        return;
    }
    Button::OnEvent(e);
}

// The caret holds one class for its state: the theme's chevron when closed, the package's up caret when open.
void ProviderButton::ShowMenuOpen(bool open)
{
    m_Caret->RemoveClass(open ? kClosedCaretClass : kOpenCaretClass);
    m_Caret->AddClass(open ? kOpenCaretClass : kClosedCaretClass);
}

float ProviderButton::MarksWidthPx() const
{
    return StyledWidthPx(*m_Dot) + StyledWidthPx(*m_Caret);
}

void ProviderButton::SizeToWidestText()
{
    float widest = 0.0f;
    for (const std::string& text : ProviderButtonWidthTexts())
        widest = std::max(widest, WidthForText(text));
    // 0 before the button has been laid out as text.
    if (widest <= 0.0f)
        return;
    const float width = std::ceil(widest + MarksWidthPx());
    const auto current = Style().Get(Style::Width);
    if (current && current->IsPx() && std::fabs(current->Value - width) <= kWidthEpsilonPx)
        return;
    Style().Set(Style::Width, StyleLength::Px(width));
    MarkDirty(UIElement::StyleDirty | UIElement::LayoutDirty);
}

void ProviderButton::FitText()
{
    if (m_Texts.empty())
        return;
    m_FittedWidthPx = GetLayoutWidth();
    // Before its first layout the button shows the whole text; then the first text that fits,
    // else the last, which its label cuts.
    std::string text = m_Texts.front();
    if (m_FittedWidthPx > 0.0f)
        for (const std::string& candidate : m_Texts)
        {
            text = candidate;
            const float needed = WidthForText(text);
            if (needed > 0.0f && needed + MarksWidthPx() <= m_FittedWidthPx + kWidthEpsilonPx)
                break;
        }
    if (GetText() != text)
        SetText(text);
}
} // namespace GameEngine
