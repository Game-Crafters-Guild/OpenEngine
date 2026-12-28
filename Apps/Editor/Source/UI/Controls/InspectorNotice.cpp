#include "UI/Controls/InspectorNotice.h"

#include "Inspectors/InspectorDragHelpers.h"
#include "Logger/Logger.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/MarkdownText.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIEvents.h"

#include <memory>
#include <optional>
#include <utility>

namespace GameEngine::EditorUI
{
namespace
{

constexpr const char* kLayoutAssetPath = "UI/controls/InspectorNotice/InspectorNotice.uxml";
constexpr const char* kStyleAssetPath = "UI/controls/InspectorNotice/InspectorNotice.css";
constexpr const char* kNoticeClass = "inspector-notice";
constexpr const char* kPlateClass = "inspector-notice-plate";
constexpr const char* kTextClass = "inspector-notice-text";
constexpr const char* kMarkdownClass = "inspector-notice-markdown";
constexpr const char* kActionClass = "inspector-notice-action";
constexpr const char* kSecondActionClass = "inspector-notice-second-action";
constexpr const char* kDismissClass = "inspector-notice-dismiss";
constexpr const char* kDismissLabel = "Dismiss";
constexpr const char* kHeadingClass = "inspector-notice-heading";
constexpr const char* kTitleClass = "inspector-notice-title";
constexpr const char* kGlyphClass = "inspector-notice-glyph";
constexpr const char* kHiddenClass = "hidden";

// The kind's suffix: the control carries inspector-notice-<kind>, and each part
// inspector-notice-<part>-<kind>, which InspectorNotice.css styles.
const char* KindSuffix(InspectorNotice::Kind kind)
{
    switch (kind)
    {
    case InspectorNotice::Kind::Information:
        return "information";
    case InspectorNotice::Kind::Error:
        return "error";
    case InspectorNotice::Kind::Warning:
        break;
    }
    return "warning";
}

// The class of a glyph that replaces the kind's own (InspectorNotice.css), or null for the kind's.
const char* GlyphClass(InspectorNotice::Glyph glyph)
{
    switch (glyph)
    {
    case InspectorNotice::Glyph::Clock:
        return "inspector-notice-glyph-clock";
    case InspectorNotice::Glyph::Check:
        return "inspector-notice-glyph-check";
    case InspectorNotice::Glyph::OfKind:
        break;
    }
    return nullptr;
}

// The kind that a layout names by its suffix, or nullopt when the name is not a kind.
std::optional<InspectorNotice::Kind> KindOfName(std::string_view name)
{
    for (const InspectorNotice::Kind kind :
         {InspectorNotice::Kind::Information, InspectorNotice::Kind::Warning, InspectorNotice::Kind::Error})
        if (name == KindSuffix(kind))
            return kind;
    return std::nullopt;
}

} // namespace

InspectorNotice::InspectorNotice(const std::string& text, Kind kind)
    : m_Kind(kind)
{
    AddClass(kNoticeClass);
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    LoadPlate(text);
    AddKindClasses();
}

void InspectorNotice::LoadPlate(const std::string& text)
{
    // The parsed plate is added whole rather than having its children moved onto this element:
    // construction has to work inside an event dispatch too, where TakeChild refuses to move
    // anything.
    std::unique_ptr<UIElement> plate = Editor::ControlLayoutLoader::Load(kLayoutAssetPath, {});
    if (!plate)
        return;
    UIElement* plateRaw = plate.get();
    AddChild(std::move(plate));

    m_Text = dynamic_cast<Label*>(InspectorDrag::FindChildByClass(plateRaw, kTextClass));
    m_Action = dynamic_cast<Button*>(InspectorDrag::FindChildByClass(plateRaw, kActionClass));
    m_SecondAction = dynamic_cast<Button*>(InspectorDrag::FindChildByClass(plateRaw, kSecondActionClass));
    m_Dismiss = dynamic_cast<Button*>(InspectorDrag::FindChildByClass(plateRaw, kDismissClass));
    if (!m_Text || !m_Action || !m_SecondAction || !m_Dismiss)
    {
        Logger::Log::Error("InspectorNotice: {} needs a Label '{}' and Buttons '{}', '{}' and '{}' in its plate.",
                           kLayoutAssetPath, kTextClass, kActionClass, kSecondActionClass, kDismissClass);
        m_Text = nullptr;
        m_Action = nullptr;
        m_SecondAction = nullptr;
        m_Dismiss = nullptr;
        return;
    }

    m_Markdown = dynamic_cast<MarkdownText*>(InspectorDrag::FindChildByClass(plateRaw, kMarkdownClass));
    m_Heading = InspectorDrag::FindChildByClass(plateRaw, kHeadingClass);
    m_Title = m_Heading ? dynamic_cast<Label*>(InspectorDrag::FindChildByClass(m_Heading, kTitleClass)) : nullptr;
    m_Glyph = m_Heading ? InspectorDrag::FindChildByClass(m_Heading, kGlyphClass) : nullptr;
    m_Plate = plateRaw;
    // A button attaches the shared button sheet to itself, which puts it after this notice's sheet
    // in the button's cascade. Attaching the notice's sheet to each button as well, after the
    // button's, lets the kind's single-class edge rule outrank the button's border color.
    m_Action->RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    m_SecondAction->RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    m_Dismiss->RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    m_Text->SetText(text);
    m_Action->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { InvokeAction(); });
    m_SecondAction->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { InvokeSecondAction(); });
    m_Dismiss->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { InvokeDismiss(); });
}

std::array<std::pair<UIElement*, const char*>, 9> InspectorNotice::KindParts()
{
    return {{{this, kNoticeClass},
             {m_Plate, kPlateClass},
             {m_Text, kTextClass},
             {m_Markdown, kTextClass},
             {m_Action, kActionClass},
             {m_SecondAction, kSecondActionClass},
             {m_Dismiss, kDismissClass},
             {m_Title, kTitleClass},
             {m_Glyph, kGlyphClass}}};
}

void InspectorNotice::AddKindClasses()
{
    const char* kindSuffix = KindSuffix(m_Kind);
    for (const auto& [part, partClass] : KindParts())
        if (part)
            part->AddClass(std::string(partClass) + "-" + kindSuffix);
}

void InspectorNotice::RemoveKindClasses()
{
    const char* kindSuffix = KindSuffix(m_Kind);
    for (const auto& [part, partClass] : KindParts())
        if (part)
            part->RemoveClass(std::string(partClass) + "-" + kindSuffix);
}

void InspectorNotice::SetKindName(const std::string& name)
{
    const std::optional<Kind> kind = KindOfName(name);
    if (!kind)
    {
        Logger::Log::Error("InspectorNotice: unknown kind '{}'; use information, warning or error", name);
        return;
    }
    RemoveKindClasses();
    m_Kind = *kind;
    AddKindClasses();
}

void InspectorNotice::SetAction(const std::string& label, const std::string& tooltip, std::function<void()> onInvoke)
{
    m_OnInvoke = std::move(onInvoke);
    if (!m_Action)
        return;
    m_Action->SetText(label);
    m_Action->SetTooltip(tooltip);
    m_Action->RemoveClass(kHiddenClass);
}

void InspectorNotice::SetActionEnabled(bool enabled)
{
    if (m_Action)
        m_Action->SetEnabled(enabled);
}

void InspectorNotice::SetSecondAction(const std::string& label, const std::string& tooltip,
                                      std::function<void()> onInvoke)
{
    m_OnSecondInvoke = std::move(onInvoke);
    if (!m_SecondAction)
        return;
    m_SecondAction->SetText(label);
    m_SecondAction->SetTooltip(tooltip);
    if (label.empty())
        m_SecondAction->AddClass(kHiddenClass);
    else
        m_SecondAction->RemoveClass(kHiddenClass);
}

void InspectorNotice::SetDismiss(const std::string& tooltip, std::function<void()> onDismiss)
{
    m_OnDismiss = std::move(onDismiss);
    if (!m_Dismiss)
        return;
    m_Dismiss->SetText(kDismissLabel);
    m_Dismiss->SetTooltip(tooltip);
    m_Dismiss->RemoveClass(kHiddenClass);
}

void InspectorNotice::SetTitle(const std::string& title)
{
    if (!m_Heading || !m_Title)
        return;
    m_Title->SetText(title);
    m_Heading->RemoveClass(kHiddenClass);
}

void InspectorNotice::SetGlyph(Glyph glyph)
{
    if (!m_Glyph)
        return;
    for (const Glyph replaced : {Glyph::Clock, Glyph::Check})
        m_Glyph->RemoveClass(GlyphClass(replaced));
    if (const char* glyphClass = GlyphClass(glyph))
        m_Glyph->AddClass(glyphClass);
}

void InspectorNotice::SetText(const std::string& text)
{
    if (!m_Text)
        return;
    m_Text->SetText(text);
    m_Text->RemoveClass(kHiddenClass);
    if (m_Markdown)
        m_Markdown->AddClass(kHiddenClass);
}

void InspectorNotice::SetMarkdownText(std::string_view markdown)
{
    if (!m_Text || !m_Markdown)
        return;
    m_Markdown->SetMarkdown(markdown);
    m_Markdown->RemoveClass(kHiddenClass);
    m_Text->AddClass(kHiddenClass);
}

void InspectorNotice::InvokeAction()
{
    if (m_OnInvoke && (!m_Action || m_Action->IsEnabled()))
        m_OnInvoke();
}

void InspectorNotice::InvokeSecondAction()
{
    if (m_OnSecondInvoke)
        m_OnSecondInvoke();
}

void InspectorNotice::InvokeDismiss()
{
    if (m_OnDismiss)
        m_OnDismiss();
}

} // namespace GameEngine::EditorUI

namespace RegisterInspectorNotice
{
// A layout declares a notice as <InspectorNotice kind="information" text="..." />.
static auto s_RegisterInspectorNotice =
    GameEngine::UIRegistration::RegisterWithFactory<GameEngine::EditorUI::InspectorNotice>(
        "InspectorNotice", []() { return std::make_unique<GameEngine::EditorUI::InspectorNotice>(std::string()); })
        .Attr("kind", &GameEngine::EditorUI::InspectorNotice::SetKindName)
        .Attr("text", &GameEngine::EditorUI::InspectorNotice::SetText);
}
