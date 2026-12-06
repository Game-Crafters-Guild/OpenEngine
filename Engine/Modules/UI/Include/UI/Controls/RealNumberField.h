#pragma once

#include "Types/FormatNumber.h"
#include "Types/ParseNumber.h"
#include "Types/Types.h"
#include "UI/Controls/NumberDisplayFit.h"
#include "UI/Controls/TextField.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace GameEngine {

namespace RealNumberFieldDetail
{
// Large integers group their digits ("50 000 000"). One switch for every number field.
inline bool s_BigNumberSpacingEnabled = true;

// The scaled drag delta for a horizontal pointer move: Shift scrubs finer.
float32 DragToChangeDelta(UIElement* element, float32 deltaX);
// True when the primary shortcut modifier is held: a drag snaps to whole numbers.
bool DragToChangeSnapsToWholeNumbers(UIElement* element);

// A plain decimal: correctly rounded to a double; a float is the double rounded to float.
inline bool ParseExactDecimal(std::string_view text, float32& outValue) { return ParseStrictDecimalFloat(text, outValue); }
inline bool ParseExactDecimal(std::string_view text, float64& outValue) { return ParseStrictDecimal(text, outValue); }

// `value` in fixed notation with at most `decimals` decimals, with thousands separators when they are on.
inline std::string FormatFixedForDisplay(double value, int decimals)
{
    std::string s = FormatFixed(value, decimals);
    return s_BigNumberSpacingEnabled ? InsertThousandsSpaces(s) : s;
}
} // namespace RealNumberFieldDetail

// The significant digits a field shows for T: what the type holds exactly.
template <typename T>
inline constexpr int kRealNumberSignificantDigits = std::is_same_v<T, float32> ? 7 : 15;

namespace RealNumberFieldDetail
{
// The decimals of the display form of a nonzero magnitude: the significant digits of T, at most 6.
template <typename T>
int AdaptiveDecimalPlaces(double magnitude)
{
    constexpr int kMaxDecimals = 6;
    return std::clamp(kRealNumberSignificantDigits<T> - static_cast<int>(std::floor(std::log10(magnitude))) - 1, 0,
                      kMaxDecimals);
}
} // namespace RealNumberFieldDetail

// Fixed notation with the significant digits of T and at most 6 decimals: the display form.
// A large integer part gets thousands separators, with or without a fraction (300 000.0001).
template <typename T>
std::string FormatFixedAdaptive(T v)
{
    const double d = static_cast<double>(v);
    const double ad = std::fabs(d);
    if (ad == 0.0)
        return "0";
    return RealNumberFieldDetail::FormatFixedForDisplay(d, RealNumberFieldDetail::AdaptiveDecimalPlaces<T>(ad));
}

// Numeric field for one float32 or float64. The display shows the significant digits of T. When that text does not
// fit the box, it shows a suffix form ("-12K"), else its start cut after a digit and an ellipsis ("2.2…"), and hover
// shows the exact value. Editing shows the exact value. A value at the limits of T shows "None".
template <typename T>
class RealNumberField : public TextFieldBase<T>
{
    static_assert(std::is_same_v<T, float32> || std::is_same_v<T, float64>, "a real number field holds float32 or float64");

public:
    using ValueType = T;

    // True for a value at the limits of T: an optional limit that is off.
    static bool IsAtLimit(T value)
    {
        return std::isinf(value) || std::fabs(value) >= std::numeric_limits<T>::max();
    }

    static bool TryParseFloat(const std::string& text, T& outValue);

    static void SetBigNumberSpacingEnabled(bool enabled) { RealNumberFieldDetail::s_BigNumberSpacingEnabled = enabled; }
    static bool IsBigNumberSpacingEnabled() { return RealNumberFieldDetail::s_BigNumberSpacingEnabled; }

    // Force a stable number of digits after the decimal point in both display
    // and edit modes. A negative value restores the adaptive formatter.
    void SetFixedDecimalPlaces(int places)
    {
        m_FixedDecimalPlaces = (places < 0) ? -1 : std::clamp(places, 0, 9);
        this->SetValueWithoutNotify(this->GetValue());
    }

    // Trim trailing zeros after the decimal point. "50.00" -> "50", "50.01" -> "50.01".
    static std::string TrimTrailingZeros(std::string s);

    // The display text of a value at the limits of T.
    static constexpr const char* kNoneText = "None";

    // The value that `text` stands for, such as "None" at the limits or "Auto" at 0. The field
    // shows `text` for the value. Clearing the text or typing `text` commits it, and editing it starts
    // from empty text.
    void SetNoneValue(T value, std::string text)
    {
        m_HasNoneValue = true;
        m_NoneValue = value;
        m_NoneText = std::move(text);
        this->SetEmptyValues(value, value);
        this->SetValueWithoutNotify(this->GetValue());
    }

    // True when `value` is the value that SetNoneValue gave a text to.
    bool IsNoneValue(T value) const { return m_HasNoneValue && value == m_NoneValue; }

    // Click-drag the value box to scrub; click without a drag to edit.
    // Matches the graph Variables panel numeric fields. Inspector rows
    // leave this off and scrub from their labels instead.
    void EnableDragToChange();
    bool IsDragToChangeEnabled() const { return m_DragToChangeEnabled; }

    // Clamp user edits (drag scrubs and typed input) to [min, max].
    // Fields are pooled and rebound; every bind must set or clear the range.
    void SetValueRange(T min, T max)
    {
        m_HasValueRange = true;
        m_ValueRangeMin = std::min(min, max);
        m_ValueRangeMax = std::max(min, max);
    }
    void ClearValueRange() { m_HasValueRange = false; }
    bool HasValueRange() const { return m_HasValueRange; }
    T ClampToValueRange(T value) const
    {
        return m_HasValueRange ? std::clamp(value, m_ValueRangeMin, m_ValueRangeMax) : value;
    }

    // Focus hook: switch between compact display and full precision.
    void OnFocusChanged(bool focused) override;
    bool OnChar(unsigned int codepoint) override;
    bool OnKey(int key, int mods, UI::IPlatformApi* platform) override;
    void OnPointerDown(float mouseX, float mouseY,
                       float x, float y, float w, float h,
                       const ResolvedStyle& style,
                       Rendering::Text::FontAtlas* font) override;
    void OnPointerDrag(float mouseX, float mouseY,
                       float x, float y, float w, float h,
                       const ResolvedStyle& style,
                       Rendering::Text::FontAtlas* font) override;
    void OnEvent(UIEvent& e) override;

    // After layout: show the display form that fits the new width.
    void OnPostLayout() override;

    /// The width this field needs to show its widest short form with no cut, in logical px: its frame and its
    /// editor's padding and border from the style, the ink of "-888K" or "-8e+307" in the editor's font, the fit's
    /// clearance and the worst snap of the mask. No value and no layout reach it. A value under 1000 has no short
    /// form: in a box narrower than its text it shows its leading digits and the cut mark. Empty with no editor or no
    /// font.
    std::optional<float> WidthToShowAnyShortForm();

protected:
    // `inputIdPrefix` names the embedded text input for automation. The input always has the class
    // float-field-input, which the value-box style rules select.
    explicit RealNumberField(const char* inputIdPrefix);

    T ConstrainTypedValue(const T& value) const override
    {
        return IsNoneValue(value) ? value : ClampToValueRange(value);
    }

private:
    bool TryParseNoneWord(const std::string& text, T& outValue) const;

    // Format the value. Compact is the display form, editing is the exact value.
    std::string FormatValue(T v, bool compact);
    // The display text that fits the laid-out box (NumberDisplayFit), with the exact value as the hover text of a
    // short or cut form. Null when the box has no width yet.
    const std::string* FitDisplayText(T v);
    // The display forms of a value, the most precise first: the display form, then the suffix forms; in the
    // scientific range, fewer mantissa digits. Returns how a text that no form fits is cut.
    NumberDisplayFit::Cut AppendDisplayForms(T v, std::vector<std::string>& forms) const;
    // The format settings that change the display forms of a value: the fit's cache key.
    uint32 DisplayFormatKey() const;
    // The ink width of the widest short form in the font of `fontBox`, in logical px; kept for the last font.
    float WidestShortFormWidth(const NumberDisplayFit::Box& fontBox);

    // From this magnitude a suffix form would need four or more digits before "T": the display is scientific.
    static constexpr double kLargestSuffixedMagnitude = 1e15;
    // The tiers of the suffix forms, the largest first.
    struct SuffixTier
    {
        double Divisor;
        char Suffix;
    };
    static constexpr SuffixTier kSuffixTiers[] = {{1e12, 'T'}, {1e9, 'B'}, {1e6, 'M'}, {1e3, 'K'}};
    // The mantissa decimals of the widest scientific form.
    static constexpr int kScientificDecimals = 6;

    static std::string CompactSuffixAt(T v, int precision);
    static std::string FormatRoundTrip(T v);
    static std::string FormatScientificTrimmed(double v, int mantissaDecimals);

    void BeginDragToChange(float mouseX);
    void UpdateDragToChange(float mouseX);
    // A move during the drag. A move with no button down ends a drag whose release went to another element.
    void MoveDragToChange(float mouseX, bool buttonDown);
    void EndDragToChange();
    // A cancel of the press or drag. A drag's value goes back to where the drag
    // started, committed through the same value-changed path.
    void CancelDragToChange();

    bool m_UseCompactFormat = true;
    int m_FixedDecimalPlaces = -1;
    NumberDisplayFit m_DisplayFit;
    NumberDisplayFit::Box m_ShortFormFontBox;
    float m_WidestShortFormPx = 0.0f;

    bool m_HasValueRange = false;
    T m_ValueRangeMin = T(0);
    T m_ValueRangeMax = T(0);

    bool m_DragToChangeEnabled = false;
    bool m_DragPending = false;
    bool m_DraggingValue = false;
    bool m_SuppressTextFocus = false;
    bool m_FocusableBeforeDrag = true;
    float m_DragStartX = 0.0f;
    T m_DragStartValue = T(0);
    bool m_HasNoneValue = false;
    T m_NoneValue = T(0);
    std::string m_NoneText;
};

} // namespace GameEngine

#include "UI/Controls/RealNumberField.inl"
