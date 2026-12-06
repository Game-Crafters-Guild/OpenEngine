#pragma once

#include "Types/Types.h"

#include <optional>
#include <span>
#include <string>

namespace GameEngine {

namespace Rendering::Text {
class FontAtlas;
}
class TextInput;
class UIManager;

// The text that a number box shows at rest: the first of its field's forms that fits the box, else a cut form that
// ends in an ellipsis, so a cut value never reads as a whole one. It keeps its last choice, so a layout pass that
// changes neither the box nor the value measures no text. Used by the real number fields and the integer field.
class NumberDisplayFit
{
public:
    // How the fit cuts a text when no form fits the box. A cut never ends at a sign: a cut that keeps no digit is the
    // ellipsis alone, for every kind of value.
    enum class Cut : uint8
    {
        // The longest start of the last form that ends in a digit, then the ellipsis.
        KeepStart,
        // The ellipsis alone. A cut of a scientific form would drop its exponent and read as a number of another size.
        EllipsisAlone,
    };

    // The room for the text inside a box and the font size, both in device px, with the font the renderer resolves
    // and what its resolver reads (UIManager::ResolveFontForStyle).
    struct Box
    {
        Rendering::Text::FontAtlas* Font = nullptr;
        const void* FontFamily = nullptr;
        int FontWeight = 0;
        uint8 FontStyle = 0;
        uint8 FontVariant = 0;
        float WidthPx = 0.0f;
        // How far the text may start left of the content box, into the left padding, when no form fits WidthPx and
        // before a cut drops a digit.
        float LeadPx = 0.0f;
        float PixelSize = 0.0f;
        float LetterSpacingPx = 0.0f;
        float ContentScale = 1.0f;

        bool operator==(const Box&) const = default;
    };

    // A text the fit shows ends this far, in logical px, inside the right edge of the renderer's mask, so a whole value
    // never touches the box border.
    static constexpr float kRightClearancePx = 2.0f;
    // The most that the renderer's snap of the mask to whole device pixels takes from a room, in device px.
    static constexpr float kWorstMaskSnapDevicePx = 0.5f;
    // The most of its left padding, in logical px, that a box gives before a form becomes a cut or a cut drops a digit.
    static constexpr float kLeftPaddingGivenPx = 4.0f;

    // The clearance, in logical px, of an editor whose right padding is `paddingRight` logical px: kRightClearancePx,
    // taken from the padding. An editor sized by its text has no padding, and its text ends at its content box.
    static float RightClearance(float paddingRight);

    // The box of `editor`: the room in which the renderer paints its text whole (RestingTextRoom: from the content
    // box's left edge to the right edge of the padding box snapped to whole device pixels), less the editor's
    // RightClearance. Its LeadPx is up to kLeftPaddingGivenPx of its left padding. Empty when the editor has no
    // laid-out width or no font.
    static std::optional<Box> EditorBox(const TextInput& editor, UIManager& owner);
    // The font part of the box of `editor`, with no room (WidthPx 0): the same at every layout. Empty with no font.
    static std::optional<Box> EditorFontBox(const TextInput& editor, UIManager& owner);

    // The width of `text` in `box` as the renderer paints it, in logical px: the right edge of its ink.
    static float TextWidth(const Box& box, const std::string& text);

    // True when the last choice was made for this box, value and format.
    bool IsCurrent(const Box& box, double value, uint32 formatKey) const;

    // Chooses the text for `forms`, the field's display forms with the most precise first, and remembers it with
    // the box, the value and the format. `forms` holds at least one form.
    void Choose(const Box& box, double value, uint32 formatKey, std::span<const std::string> forms, Cut cut);

    const std::string& GetShown() const { return m_Shown; }
    // True when the shown text is not the first form: a shorter form or a cut one.
    bool IsShortForm() const { return m_IsShortForm; }
    // How far the shown text starts left of the content box, in logical px: 0 unless the form or the cut fitted only
    // with the box's lead.
    float GetLeadPx() const;

private:
    friend struct NumberDisplayFitTestAccess;

    static float MeasureWidth(const Box& box, const std::string& text);
    // The cut of `text` in the room and the lead; `outWidthPx` gets the width of the text it returns.
    static std::string CutToFit(const Box& box, const std::string& text, Cut cut, float& outWidthPx);

    Box m_Box;
    uint64 m_ValueBits = 0;
    uint32 m_FormatKey = 0;
    bool m_HasChoice = false;
    bool m_IsShortForm = false;
    float m_LeadPx = 0.0f;
    std::string m_Shown;

    // The text measures and the choices of every fit since the start of the process; a test reads them.
    static uint64 TextMeasureCount();
    static uint64 ChoiceCount();
};

} // namespace GameEngine
