#pragma once

// Finds the texts in a scene value. Private to the scene sources: each reader that looks for a character outside the
// quotes of a value asks this one rule.

#include "Scene/SceneValue.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace GameEngine::Scene
{

/// The start of a text in which a backslash is an escape. Without the mark `e`, a backslash is itself.
inline constexpr std::string_view kEscapedTextStart = "e\"";

/// Says which characters of a value are in a text. Asked for each character, from the first one on.
class QuoteScan
{
  public:
    explicit QuoteScan(std::string_view value) : m_Value(value) {}

    /// True when the character at `at` is in a text or is one of its quotes.
    bool IsInText(std::size_t at)
    {
        const char character = m_Value[at];
        switch (m_Place)
        {
        case Place::Escape:
            m_Place = Place::EscapedText;
            return true;
        case Place::EscapedText:
            if (character == '\\')
                m_Place = Place::Escape;
            else if (character == '"')
                m_Place = Place::Outside;
            return true;
        case Place::Outside:
        case Place::PlainText:
            break;
        }
        // A quote after a backslash neither starts nor ends a text without escapes.
        const bool isInPlainText = m_Place == Place::PlainText;
        if (character != '"' || (at > 0 && m_Value[at - 1] == '\\'))
            return isInPlainText;
        if (isInPlainText)
            m_Place = Place::Outside;
        else
            m_Place = HasEscapeMarkBefore(at) ? Place::EscapedText : Place::PlainText;
        return true;
    }

  private:
    enum class Place : std::uint8_t
    {
        Outside,
        PlainText,
        EscapedText,
        Escape // the character after a backslash of an escaped text
    };

    // The mark is a word of its own, so the "e" that ends another word is none.
    bool HasEscapeMarkBefore(std::size_t quote) const
    {
        return quote > 0 && m_Value.substr(quote - 1).starts_with(kEscapedTextStart) &&
               (quote == 1 || !IsIdentifier(m_Value.substr(quote - 2, 1)));
    }

    std::string_view m_Value;
    Place m_Place = Place::Outside;
};

} // namespace GameEngine::Scene
