#pragma once

#include "UI/Controls/TextArea.h"

#include <functional>

namespace GameEngine
{

struct UIEvent;

/// The AI Assistant's input: a TextArea whose key-down events pass through a filter
/// first, so the panel can take Esc (stop) and Up/Down (recall)
/// before the text area edits with them. A paste while the clipboard holds no text
/// goes to the paste hook, which can add the clipboard's image to the prompt.
class PromptTextArea final : public TextArea
{
public:
    /// Returns true when it handled the key; the text area then ignores it.
    using KeyFilter = std::function<bool(UIEvent&)>;
    /// Returns true when it took the paste; the text area then ignores the key.
    using PasteWithoutText = std::function<bool()>;

    void SetKeyFilter(KeyFilter filter);
    /// `paste` runs when the user presses the paste shortcut while the clipboard holds no text. A paste
    /// of text stays the text area's.
    void SetOnPasteWithoutText(PasteWithoutText paste);

    void OnEvent(UIEvent& event) override;

private:
    // The key is the paste shortcut, and the clipboard that the text area pastes from holds no text.
    static bool IsPasteWithoutText(const UIEvent& event);

    KeyFilter m_KeyFilter;
    PasteWithoutText m_PasteWithoutText;
};

} // namespace GameEngine
