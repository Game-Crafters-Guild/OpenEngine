#pragma once

#include "UI/UIPlatform.h"

#include <string>
#include <utility>

namespace GameEngine::EditorTesting
{
/// A clipboard that holds one text, for the cut, copy and paste keys of a text control.
class ClipboardPlatform final : public UI::IPlatformApi
{
public:
    explicit ClipboardPlatform(std::string text = {}) : m_Text(std::move(text)) {}
    std::string GetClipboardText() const override { return m_Text; }
    void SetClipboardText(const char* utf8) override { m_Text = utf8 ? utf8 : ""; }

private:
    std::string m_Text;
};
} // namespace GameEngine::EditorTesting
