#pragma once

#include "UI/UIElement.h"

#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine
{
class Button;
class Label;
class MarkdownText;

namespace EditorUI
{

// A notice in an inspector: a statement, up to two actions that resolve it, and an optional Dismiss.
// Its parts come from InspectorNotice.uxml in the constructor, so a tree scan reads them before layout.
// The kind is a class on the control and on each part: plate, glyph, title, text, both actions, dismiss.
class InspectorNotice : public UIElement
{
public:
    enum class Kind
    {
        Warning,
        Information,
        // Something failed: the error text colour on a red wash.
        Error,
    };

    // The heading's glyph: the kind's own, a clock for a wait, or a check mark for a success.
    enum class Glyph
    {
        OfKind,
        Clock,
        Check,
    };

    explicit InspectorNotice(const std::string& text, Kind kind = Kind::Warning);

    // Shows the action button with `label` and `tooltip`; a click calls `onInvoke`.
    void SetAction(const std::string& label, const std::string& tooltip, std::function<void()> onInvoke);

    // Makes the action button active or inactive. An inactive button keeps its place, its label and the
    // inactive look of a button, and a click on it calls nothing.
    void SetActionEnabled(bool enabled);

    // Shows a second action button after the first, with `label` and `tooltip`; a click calls `onInvoke`. An empty
    // `label` hides the button.
    void SetSecondAction(const std::string& label, const std::string& tooltip, std::function<void()> onInvoke);

    // Shows the Dismiss button, after the action, with `tooltip`; a click calls `onDismiss`. The owner
    // decides what dismissing means and how long it lasts, and hides the notice itself.
    void SetDismiss(const std::string& tooltip, std::function<void()> onDismiss);

    // Opens the notice with a heading: the kind's glyph and `title`, above the text.
    void SetTitle(const std::string& title);

    // Draws `glyph` in the heading, in the kind's color.
    void SetGlyph(Glyph glyph);

    /// Sets the kind by its layout name: information, warning or error. An unknown name keeps the
    /// kind and logs an error that names the valid kinds.
    void SetKindName(const std::string& name);

    // Shows `text` as the notice's plain text, in place of any Markdown text.
    void SetText(const std::string& text);

    // Shows `markdown` in place of the plain text, through the UI module's MarkdownText: inline code in
    // the code font.
    void SetMarkdownText(std::string_view markdown);

protected:
    // The parts a subclass fits to its width or relabels; null when the layout did not load.
    MarkdownText* GetMarkdownText() const { return m_Markdown; }
    Button* GetAction() const { return m_Action; }
    Button* GetSecondAction() const { return m_SecondAction; }

private:
    // Builds the parts from the layout and shows `text`; logs and keeps every part null when the layout
    // does not load or lacks one.
    void LoadPlate(const std::string& text);
    // Each element that carries a class of the kind, with the base class that the kind's suffix
    // extends (InspectorNotice.css). A part that did not load is null.
    std::array<std::pair<UIElement*, const char*>, 9> KindParts();
    void AddKindClasses();
    void RemoveKindClasses();
    void InvokeAction();
    void InvokeSecondAction();
    void InvokeDismiss();

    // Owned children, built in the constructor from the layout and never replaced. Null only when
    // the layout did not load, which is logged.
    Kind m_Kind = Kind::Warning;
    UIElement* m_Plate = nullptr;
    Label* m_Text = nullptr;
    MarkdownText* m_Markdown = nullptr;
    Button* m_Action = nullptr;
    Button* m_SecondAction = nullptr;
    Button* m_Dismiss = nullptr;
    UIElement* m_Heading = nullptr;
    Label* m_Title = nullptr;
    UIElement* m_Glyph = nullptr;
    std::function<void()> m_OnInvoke;
    std::function<void()> m_OnSecondInvoke;
    std::function<void()> m_OnDismiss;
};

} // namespace EditorUI
} // namespace GameEngine
