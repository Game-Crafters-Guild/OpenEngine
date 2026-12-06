#pragma once

// The definitions of RealNumberField (RealNumberField.h).

#include "NumericExpression/NumericExpression.h"
#include "Types/StringUtils.h"

#include <cctype>
#include <charconv>
#include <format>
#include <iterator>
#include <string_view>

namespace GameEngine {

namespace RealNumberFieldDetail
{
// True when the selection covers the whole text of the editor.
inline bool IsWholeTextSelected(const TextInput& editor)
{
    const int selectionFirst = std::min(editor.GetSelectionStart(), editor.GetSelectionEnd());
    const int selectionLast = std::max(editor.GetSelectionStart(), editor.GetSelectionEnd());
    return selectionFirst == 0 && selectionLast == static_cast<int>(editor.GetValue().size());
}

// True when `value` is finite and rounds to a finite T: RoundsToFiniteFloat (ParseNumber.h) for a float.
template <typename T>
bool RoundsToFinite(double value)
{
    if constexpr (std::is_same_v<T, float32>)
        return RoundsToFiniteFloat(value);
    else
        return std::isfinite(value);
}
} // namespace RealNumberFieldDetail

template <typename T>
RealNumberField<T>::RealNumberField(const char* inputIdPrefix)
{
    this->AddClass("float-field");
    // Control styling is a UI module UIStyle asset, shared by every real number field.
    this->RequestSubtreeStyleAssetPath("UI/controls/FloatField.css", "editor");
    this->ConfigureEditorIdentity(inputIdPrefix, "float-field-input");
    if (TextInput* editor = this->GetTextInput())
        editor->AddClass("numeric-field-input");

    this->SetFilterFunction([](const std::string& raw, bool /*isFinal*/)
    {
        return FilterNumericExpressionInput(raw);
    });
    this->SetParseFunction([this](const std::string& textValue, T& out, bool /*isFinal*/)
    {
        return this->TryParseNoneWord(textValue, out) || TryParseFloat(textValue, out);
    });
    this->SetFormatFunction([this](T v)
    {
        return this->FormatValue(v, this->m_UseCompactFormat);
    });

    this->SetEmptyValues(T(0), T(0));
    this->SetValue(T(0));
}

template <typename T>
void RealNumberField<T>::OnFocusChanged(bool focused)
{
    if (m_DragToChangeEnabled && focused && (m_DragPending || m_SuppressTextFocus))
        return;
    if (!focused)
        m_SuppressTextFocus = false;
    TextFieldBase<T>::OnFocusChanged(focused);

    TextInput* editor = this->GetTextInput();
    const bool selectAll = focused && editor && RealNumberFieldDetail::IsWholeTextSelected(*editor);
    m_UseCompactFormat = !focused;
    // A mixed field keeps its dash: a write of the primary value would end the mixed state.
    if (!this->IsMixed())
        this->SetValueWithoutNotify(this->GetValue());
    // The editing text can be longer than the display text that the focus selected: select all of it.
    if (selectAll)
        this->SelectAll();
}

// A suffix form at a given precision: 2 -> "50.43B", 1 -> "50.4B", 0 -> "50B". From
// kLargestSuffixedMagnitude the scientific form. Empty when the value is too small for a suffix.
// The tier follows the rounded digits: digits that round to 1000 read as 1 of the next tier; above "T" that is 1e+15.
template <typename T>
std::string RealNumberField<T>::CompactSuffixAt(T v, int precision)
{
    const double mag = std::fabs(static_cast<double>(v));
    const bool negative = v < T(0);
    if (mag < 1e3)
        return "";
    if (mag >= kLargestSuffixedMagnitude)
        return FormatScientificTrimmed(v, kScientificDecimals);

    constexpr std::string_view kOneThousand = "1000";
    const std::string sign = negative ? "-" : "";
    for (std::size_t tier = 0; tier < std::size(kSuffixTiers); ++tier)
    {
        if (mag < kSuffixTiers[tier].Divisor)
            continue;
        const std::string digits = FormatFixed(mag / kSuffixTiers[tier].Divisor, precision);
        if (digits != kOneThousand)
            return sign + digits + kSuffixTiers[tier].Suffix;
        if (tier == 0)
            return FormatScientificTrimmed(negative ? T(-kLargestSuffixedMagnitude) : T(kLargestSuffixedMagnitude),
                                           kScientificDecimals);
        const std::size_t next = tier - 1;
        return sign + FormatFixed(mag / kSuffixTiers[next].Divisor, precision) + kSuffixTiers[next].Suffix;
    }
    return "";
}

template <typename T>
void RealNumberField<T>::OnPostLayout()
{
    TextFieldBase<T>::OnPostLayout();

    // The display form depends on the laid-out width. Editing shows the exact value, which does not, and a mixed
    // field keeps its dash.
    if (!m_UseCompactFormat || this->IsMixed())
        return;
    const std::string display = FormatValue(this->GetValue(), true);
    if (this->GetEditorText() != display)
        this->SetEditorText(display);
}

template <typename T>
const std::string* RealNumberField<T>::FitDisplayText(T v)
{
    // Measure against the embedded TextInput, not the outer field. The editor
    // owns the rendered text box and can be narrower than the field container.
    TextInput* editor = this->GetTextInput();
    UIManager* owner = this->GetOwnerManager();
    const std::optional<NumberDisplayFit::Box> box =
        editor && owner ? NumberDisplayFit::EditorBox(*editor, *owner) : std::nullopt;
    if (!box)
        return nullptr;

    // On a cache hit nothing is formatted and no text is assigned.
    const double value = static_cast<double>(v);
    const uint32 formatKey = DisplayFormatKey();
    if (m_DisplayFit.IsCurrent(*box, value, formatKey))
        return &m_DisplayFit.GetShown();

    std::vector<std::string> forms;
    NumberDisplayFit::Cut cut = NumberDisplayFit::Cut::KeepStart;
    if (m_FixedDecimalPlaces >= 0)
        forms.push_back(std::format("{:.{}f}", v, m_FixedDecimalPlaces));
    else
        cut = AppendDisplayForms(v, forms);
    m_DisplayFit.Choose(*box, value, formatKey, forms, cut);
    if (m_DisplayFit.IsShortForm())
        this->SetEditorShortForm(m_DisplayFit.GetShown(), FormatValue(v, /*compact=*/false));
    else
        this->SetEditorShortForm({}, {});
    this->SetEditorRestLead(m_DisplayFit.GetShown(), m_DisplayFit.GetLeadPx());
    return &m_DisplayFit.GetShown();
}

template <typename T>
std::optional<float> RealNumberField<T>::WidthToShowAnyShortForm()
{
    TextInput* editor = this->GetTextInput();
    UIManager* owner = this->GetOwnerManager();
    if (!editor || !owner)
        return std::nullopt;
    const std::optional<NumberDisplayFit::Box> fontBox = NumberDisplayFit::EditorFontBox(*editor, *owner);
    if (!fontBox)
        return std::nullopt;

    // The text starts after the editor's left padding and border and may run through its right padding to the inner
    // edge of its right border (RestingTextRoom); the field adds its own padding, border and the editor's margins.
    const LayoutInputs& field = this->GetResolvedStyle().Layout;
    const LayoutInputs& input = editor->GetResolvedStyle().Layout;
    const float fieldFrame = field.Padding.Left + field.Padding.Right + field.BorderWidth.Left +
                             field.BorderWidth.Right + input.Margin.Left + input.Margin.Right;
    const float inputFrame = input.Padding.Left + input.BorderWidth.Left + input.BorderWidth.Right;
    const float snap = NumberDisplayFit::kWorstMaskSnapDevicePx / fontBox->ContentScale;
    const float need = fieldFrame + inputFrame + WidestShortFormWidth(*fontBox) +
                       NumberDisplayFit::RightClearance(input.Padding.Right) + snap;
    // A floor of the field or of its editor (a min-width in the sheet) holds at every width.
    const float fieldFloor = field.MinWidth.IsPx() ? field.MinWidth.Value : 0.0f;
    const float inputFloor = input.MinWidth.IsPx() ? input.MinWidth.Value + fieldFrame : 0.0f;
    return std::max({need, fieldFloor, inputFloor});
}

template <typename T>
float RealNumberField<T>::WidestShortFormWidth(const NumberDisplayFit::Box& fontBox)
{
    if (m_WidestShortFormPx > 0.0f && m_ShortFormFontBox == fontBox)
        return m_WidestShortFormPx;

    // The widest digit, then the short forms that use it the most: three digits before a suffix ("-888K") and one
    // before an exponent of three digits ("-8e+307"). The exponent is a double's, so every real field of a column
    // needs the same width.
    constexpr char kDigits[] = "123456789";
    char widestDigit = '8';
    float widestDigitPx = 0.0f;
    for (const char digit : std::string_view(kDigits))
    {
        const float width = NumberDisplayFit::TextWidth(fontBox, std::string(1, digit));
        if (width > widestDigitPx)
        {
            widestDigitPx = width;
            widestDigit = digit;
        }
    }
    const double digit = static_cast<double>(widestDigit - '0');
    constexpr double kThreeDigits = 111.0;
    constexpr double kWidestExponents[] = {1e307, 1e-307};
    float widest = 0.0f;
    for (const SuffixTier& tier : kSuffixTiers)
    {
        const std::string form = CompactSuffixAt(T(-digit * kThreeDigits * tier.Divisor), 0);
        widest = std::max(widest, NumberDisplayFit::TextWidth(fontBox, form));
    }
    for (const double exponent : kWidestExponents)
        widest = std::max(widest, NumberDisplayFit::TextWidth(fontBox, FormatScientificTrimmed(-digit * exponent, 0)));

    m_ShortFormFontBox = fontBox;
    m_WidestShortFormPx = widest;
    return widest;
}

template <typename T>
NumberDisplayFit::Cut RealNumberField<T>::AppendDisplayForms(T v, std::vector<std::string>& forms) const
{
    // The display form first. A form that drops a digit of it is a cut and ends in the ellipsis; a suffix form
    // ("-12K") and a scientific form with fewer mantissa digits keep their own mark of scale.
    const double d = static_cast<double>(v);
    const double magnitude = std::fabs(d);
    if (v == T(0))
    {
        forms.push_back("0");
        return NumberDisplayFit::Cut::KeepStart;
    }
    // A value that six decimals show as "0" shows in the scientific form, as a value from 1e15 does.
    if (magnitude >= kLargestSuffixedMagnitude || FormatFixedAdaptive(v) == "0")
    {
        for (int decimals = kScientificDecimals; decimals >= 0; --decimals)
        {
            std::string form = FormatScientificTrimmed(v, decimals);
            if (forms.empty() || forms.back() != form)
                forms.push_back(std::move(form));
        }
        return NumberDisplayFit::Cut::EllipsisAlone;
    }

    forms.push_back(FormatFixedAdaptive(v));
    constexpr int kSuffixDecimals[] = {2, 1, 0};
    for (const int decimals : kSuffixDecimals)
    {
        std::string suffixed = CompactSuffixAt(v, decimals);
        if (!suffixed.empty() && forms.back() != suffixed)
            forms.push_back(std::move(suffixed));
    }
    // A suffix form that rounds past "T" is scientific: its cut would drop the exponent.
    return forms.back().find('e') != std::string::npos ? NumberDisplayFit::Cut::EllipsisAlone
                                                       : NumberDisplayFit::Cut::KeepStart;
}

template <typename T>
uint32 RealNumberField<T>::DisplayFormatKey() const
{
    const uint32 fixedDecimals = static_cast<uint32>(m_FixedDecimalPlaces + 1);
    const uint32 spacing = RealNumberFieldDetail::s_BigNumberSpacingEnabled ? 1u : 0u;
    return (fixedDecimals << 1) | spacing;
}

template <typename T>
std::string RealNumberField<T>::TrimTrailingZeros(std::string s)
{
    const std::size_t dot = s.find('.');
    if (dot != std::string::npos)
    {
        std::size_t last = s.find_last_not_of('0');
        if (last == dot)
            --last;  // nothing after the point -> drop it too
        s.erase(last + 1);
    }
    return s;
}

// The shortest text that parses back to the same T: the focused editing form. Magnitudes a
// person types as plain digits (1000000000, 0.0005) stay in fixed notation.
template <typename T>
std::string RealNumberField<T>::FormatRoundTrip(T v)
{
    constexpr T kSmallestFixed = T(1e-4);
    constexpr T kLargestFixed = T(1e15);
    const T magnitude = std::fabs(v);
    const std::chars_format format = (magnitude >= kSmallestFixed && magnitude < kLargestFixed)
                                         ? std::chars_format::fixed
                                         : std::chars_format::general;
    char text[64];
    const auto result = std::to_chars(text, text + sizeof(text), v, format);
    return std::string(text, result.ptr);
}

// Scientific notation with at most `mantissaDecimals` decimals and without redundant zeros ("3e-6", "3.01e-6").
template <typename T>
std::string RealNumberField<T>::FormatScientificTrimmed(double v, int mantissaDecimals)
{
    std::string s = std::format("{:.{}e}", v, mantissaDecimals);

    const std::size_t ePos = s.find('e');
    if (ePos == std::string::npos)
        return s;

    std::string mantissa = TrimTrailingZeros(s.substr(0, ePos));
    std::string exponent = s.substr(ePos);
    // "e-06" -> "e-6", "e+03" -> "e+3".
    if (exponent.size() >= 2 && (exponent[1] == '+' || exponent[1] == '-'))
    {
        std::string sign(1, exponent[1]);
        const int64 expNum = ParseInt(std::string_view(exponent).substr(2)).value_or(0);
        exponent = "e" + sign + std::to_string(expNum);
    }
    return mantissa + exponent;
}

template <typename T>
std::string RealNumberField<T>::FormatValue(T v, bool compact)
{
    if (compact && IsNoneValue(v))
        return m_NoneText;
    if (compact && IsAtLimit(v))
        return kNoneText;
    if (!compact && IsNoneValue(v))
        return {};

    // Fixed decimals: the same text in both forms, cut with an ellipsis when it does not fit the box.
    if (m_FixedDecimalPlaces >= 0)
    {
        if (compact)
        {
            if (const std::string* fitted = FitDisplayText(v))
                return *fitted;
        }
        return std::format("{:.{}f}", v, m_FixedDecimalPlaces);
    }

    // Focused (editing): the shortest exact round trip, never the display rounding.
    if (!compact)
        return v == T(0) ? std::string("0") : FormatRoundTrip(v);

    // The display form: the widest text that fits the laid-out box. Every refresh of the value takes this
    // path, so a commit or a row refresh between two layout passes keeps every digit that fits.
    if (const std::string* fitted = FitDisplayText(v))
        return *fitted;
    if (v == T(0))
        return "0";

    // Before the box has a width: the suffix form from 1e3.
    if (std::string suffixed = CompactSuffixAt(v, 2); !suffixed.empty())
        return suffixed;
    if (std::fabs(static_cast<double>(v)) < 1e-3)
        return FormatScientificTrimmed(v, kScientificDecimals);
    return FormatFixedAdaptive(v);
}

// The multiplier of a suffix character, or 1 for a character that is not a suffix.
inline double SuffixToMultiplier(char c)
{
    switch (ToLowerAscii(std::string_view(&c, 1))[0])
    {
        case 'k': return 1e3;
        case 'm': return 1e6;
        case 'b': return 1e9;
        case 't': return 1e12;
        default:  return 1.0;
    }
}

template <typename T>
bool RealNumberField<T>::TryParseNoneWord(const std::string& text, T& outValue) const
{
    if (!m_HasNoneValue || !EqualsIgnoreCase(TrimWhitespaceView(text), m_NoneText))
        return false;
    outValue = m_NoneValue;
    return true;
}

template <typename T>
bool RealNumberField<T>::TryParseFloat(const std::string& text, T& outValue)
{
    // A plain number parses through the strict decimal parser, so the exact text of the editing form
    // commits the same value. The expression evaluator can be one unit in the last place off.
    // The display form's thousands spaces parse too.
    T exact = T(0);
    if (RealNumberFieldDetail::ParseExactDecimal(RemoveThousandsSpaces(text), exact))
    {
        outValue = exact;
        return true;
    }

    // A compact suffix ("1.5k", "2M", "-3.2b", "100T").
    if (!text.empty() && std::isalpha(static_cast<unsigned char>(text.back())))
    {
        const double mult = SuffixToMultiplier(text.back());
        const std::string_view prefix = std::string_view(text).substr(0, text.size() - 1);
        double num = 0.0;
        if (mult != 1.0 && ParseStrictDecimal(prefix, num) && RealNumberFieldDetail::RoundsToFinite<T>(num * mult))
        {
            outValue = static_cast<T>(num * mult);
            return true;
        }
    }

    // Plain numbers, expressions ("2+2") and scientific notation ("1.5e-3").
    double v = 0.0;
    if (!TryEvaluateNumericExpression(text, v) || !RealNumberFieldDetail::RoundsToFinite<T>(v))
        return false;
    outValue = static_cast<T>(v);
    return true;
}

template <typename T>
void RealNumberField<T>::EnableDragToChange()
{
    if (m_DragToChangeEnabled)
        return;

    m_DragToChangeEnabled = true;
    this->AddClass("float-field-drag-to-change");

    TextInput* editor = this->GetTextInput();
    if (!editor)
        return;

    editor->RegisterEventHandler(kEventMouseDown, [this, editor](UIEvent& e)
    {
        // A disabled control never activates: no scrub, and no capture that would swallow the press.
        if (e.Button != 0 || !this->IsEnabled())
            return;
        BeginDragToChange(e.X);
        e.Capture(editor);
        e.Stop();
    });
    editor->RegisterEventHandler(kEventMouseMove, [this](UIEvent& e)
    {
        if (!m_DragPending && !m_DraggingValue)
            return;
        MoveDragToChange(e.X, e.ButtonDown);
        e.Stop();
    });
    editor->RegisterEventHandler(kEventMouseUp, [this](UIEvent& e)
    {
        if (e.Button != 0 || (!m_DragPending && !m_DraggingValue))
            return;
        EndDragToChange();
        e.Stop();
    });
    editor->RegisterEventHandler(kEventMouseCancel, [this](UIEvent& e)
    {
        if (!m_DragPending && !m_DraggingValue)
            return;
        CancelDragToChange();
        e.Stop();
    });
}

template <typename T>
void RealNumberField<T>::BeginDragToChange(float mouseX)
{
    m_SuppressTextFocus = false;
    m_FocusableBeforeDrag = this->IsFocusable();
    this->SetFocusable(false);
    if (UIManager* owner = this->GetOwnerManager())
        owner->SetFocusById({});
    RealNumberField<T>::OnFocusChanged(false);
    m_DragPending = true;
    m_DraggingValue = false;
    m_DragStartX = mouseX;
    m_DragStartValue = this->GetValue();
}

template <typename T>
void RealNumberField<T>::UpdateDragToChange(float mouseX)
{
    constexpr float kDragToChangeThresholdPx = 4.0f;
    if (!m_DragPending && !m_DraggingValue)
        return;

    const float deltaX = mouseX - m_DragStartX;
    if (!m_DraggingValue && std::fabs(deltaX) <= kDragToChangeThresholdPx)
        return;

    if (!m_DraggingValue)
    {
        m_SuppressTextFocus = true;
        if (UIManager* owner = this->GetOwnerManager())
            owner->LockCapturedPointer();
    }
    m_DraggingValue = true;

    T newValue = m_DragStartValue + static_cast<T>(RealNumberFieldDetail::DragToChangeDelta(this, deltaX));
    if (RealNumberFieldDetail::DragToChangeSnapsToWholeNumbers(this))
        newValue = std::round(newValue);
    this->SetValue(ClampToValueRange(newValue));
    this->NotifyValueChanging();
}

template <typename T>
void RealNumberField<T>::MoveDragToChange(float mouseX, bool buttonDown)
{
    if (buttonDown)
    {
        UpdateDragToChange(mouseX);
        return;
    }
    // The release went to another element. A drag commits the value it reached, as a release does; a press that
    // did not become a drag ends without the focus, as a press released on another element is no click.
    if (m_DraggingValue)
        EndDragToChange();
    else
        CancelDragToChange();
}

template <typename T>
void RealNumberField<T>::EndDragToChange()
{
    const bool wasDragging = m_DraggingValue;
    m_DragPending = false;
    m_DraggingValue = false;
    if (wasDragging)
    {
        RealNumberField<T>::OnFocusChanged(false);
        m_SuppressTextFocus = false;
        this->NotifyValueChanged();
        this->PostSafeAction([this, focusable = m_FocusableBeforeDrag]()
        {
            this->SetFocusable(focusable);
        });
        return;
    }

    this->SetFocusable(m_FocusableBeforeDrag);
    m_SuppressTextFocus = false;
    RealNumberField<T>::OnFocusChanged(true);
    this->SelectAll();
}

template <typename T>
void RealNumberField<T>::CancelDragToChange()
{
    const bool wasDragging = m_DraggingValue;
    m_DragPending = false;
    m_DraggingValue = false;
    m_SuppressTextFocus = false;
    this->SetFocusable(m_FocusableBeforeDrag);
    if (!wasDragging)
        return;
    this->SetValue(m_DragStartValue);
    RealNumberField<T>::OnFocusChanged(false);
    this->NotifyValueChanged();
}

template <typename T>
bool RealNumberField<T>::OnChar(unsigned int codepoint)
{
    if (m_DragToChangeEnabled && m_SuppressTextFocus)
        return false;
    return TextFieldBase<T>::OnChar(codepoint);
}

template <typename T>
bool RealNumberField<T>::OnKey(int key, int mods, UI::IPlatformApi* platform)
{
    if (m_DragToChangeEnabled && m_SuppressTextFocus)
        return false;
    return TextFieldBase<T>::OnKey(key, mods, platform);
}

template <typename T>
void RealNumberField<T>::OnPointerDown(float mouseX, float mouseY,
                                       float x, float y, float w, float h,
                                       const ResolvedStyle& style,
                                       Rendering::Text::FontAtlas* font)
{
    if (m_DragToChangeEnabled)
    {
        BeginDragToChange(mouseX);
        return;
    }
    TextFieldBase<T>::OnPointerDown(mouseX, mouseY, x, y, w, h, style, font);
}

template <typename T>
void RealNumberField<T>::OnPointerDrag(float mouseX, float mouseY,
                                       float x, float y, float w, float h,
                                       const ResolvedStyle& style,
                                       Rendering::Text::FontAtlas* font)
{
    if (m_DragToChangeEnabled)
    {
        UpdateDragToChange(mouseX);
        return;
    }
    TextFieldBase<T>::OnPointerDrag(mouseX, mouseY, x, y, w, h, style, font);
}

template <typename T>
void RealNumberField<T>::OnEvent(UIEvent& e)
{
    Field<T>::OnEvent(e);
    if (m_DragToChangeEnabled && e.Id == kEventMouseUp && (m_DragPending || m_DraggingValue))
    {
        EndDragToChange();
        e.Stop();
    }
}

} // namespace GameEngine
