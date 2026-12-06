#include "PromptTextArea.h"

#include "Input/KeyCodes.h"
#include "UI/UIEvents.h"
#include "UI/UIPlatform.h"

#include <utility>

namespace GameEngine
{

void PromptTextArea::SetKeyFilter(KeyFilter filter)
{
    m_KeyFilter = std::move(filter);
}

void PromptTextArea::SetOnPasteWithoutText(PasteWithoutText paste)
{
    m_PasteWithoutText = std::move(paste);
}

void PromptTextArea::OnEvent(UIEvent& event)
{
    if (event.Id == kEventKeyDown && m_KeyFilter && m_KeyFilter(event))
        return;
    // A paste that the hook takes must not reach the shortcuts behind the panel.
    if (event.Id == kEventKeyDown && m_PasteWithoutText && IsPasteWithoutText(event) && m_PasteWithoutText())
    {
        event.Stop();
        return;
    }
    TextArea::OnEvent(event);
}

bool PromptTextArea::IsPasteWithoutText(const UIEvent& event)
{
    // The same shortcut and the same clipboard as the text area's own paste (TextArea::OnKey).
    return event.Key == Input::kKeyCode_V && Input::IsPrimaryShortcutModifier(event.Mods) && event.Platform &&
           event.Platform->GetClipboardText().empty();
}

} // namespace GameEngine
