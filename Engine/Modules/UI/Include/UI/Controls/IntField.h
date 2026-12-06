#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>

#include "UI/Controls/DoubleField.h"
#include "UI/Controls/NumberDisplayFit.h"
#include "UI/Controls/TextField.h"
#include "NumericExpression/NumericExpression.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

namespace GameEngine {

// Numeric field for editing a single integer value. Shares the real number fields' math
// expression syntax (sin, sqrt, pi, etc.), rounding to the nearest integer on commit.
// A value too wide for its box shows cut with an ellipsis, and hover shows the whole value.
class IntField : public TextFieldBase<int>
{
public:
    using ValueType = int;

    IntField();

    // Optional inclusive clamp applied whenever the value is set or typed.
    // Call with equal min/max to enforce a fixed value.
    void SetRange(int minVal, int maxVal) { m_Min = minVal; m_Max = maxVal; m_HasRange = true; }
    void ClearRange() { m_HasRange = false; }

    void SetValue(const int& v) override
    {
        TextFieldBase<int>::SetValue(m_HasRange ? std::clamp(v, m_Min, m_Max) : v);
    }

    /// Parses `text` as the field's value. A whole decimal integer is read exactly; any other text is
    /// read in double as a numeric expression and rounded to the nearest integer. Every finite value past
    /// the range of `int` is clamped to that range. Returns false when the text is not a finite number.
    static bool TryParseInt(const std::string& text, int& outValue);

    // Focus shows the whole value for editing; blur shows the text that fits the box.
    void OnFocusChanged(bool focused) override;
    // After layout: show the text that fits the new width.
    void OnPostLayout() override;

protected:
    int ConstrainTypedValue(const int& value) const override
    {
        return m_HasRange ? std::clamp(value, m_Min, m_Max) : value;
    }

private:
    static std::string FormatInt(int v);
    // The text at rest: the whole value when it fits the laid-out box, else its cut form, whose hover shows the
    // whole value. The whole value while focused or before the box has a width.
    std::string FormatDisplay(int v);

    bool m_HasRange = false;
    int  m_Min = 0;
    int  m_Max = 0;
    bool m_ShowsDisplayForm = true;
    NumberDisplayFit m_DisplayFit;
};

inline IntField::IntField()
{
    AddClass("int-field");
    ConfigureEditorIdentity("int-input-", "int-field-input");
    if (TextInput* editor = GetTextInput())
        editor->AddClass("numeric-field-input");

    SetFilterFunction([](const std::string& raw, bool /*isFinal*/)
    {
        return FilterNumericExpressionInput(raw);
    });

    SetParseFunction([](const std::string& textValue, int& out, bool /*isFinal*/)
    {
        return TryParseInt(textValue, out);
    });

    SetFormatFunction([this](int v)
    {
        return FormatDisplay(v);
    });
    SetEditFormatFunction([](int v)
    {
        return FormatInt(v);
    });

    SetEmptyValues(0, 0);

    SetValue(0);
}

inline std::string IntField::FormatInt(int v)
{
    return std::to_string(v);
}

inline std::string IntField::FormatDisplay(int v)
{
    TextInput* editor = GetTextInput();
    UIManager* owner = GetOwnerManager();
    const std::optional<NumberDisplayFit::Box> box =
        m_ShowsDisplayForm && editor && owner ? NumberDisplayFit::EditorBox(*editor, *owner) : std::nullopt;
    if (!box)
        return FormatInt(v);

    // On a cache hit nothing is formatted and no text is assigned.
    const double value = static_cast<double>(v);
    constexpr uint32 kFormatKey = 0;
    if (!m_DisplayFit.IsCurrent(*box, value, kFormatKey))
    {
        const std::string whole = FormatInt(v);
        m_DisplayFit.Choose(*box, value, kFormatKey, std::span<const std::string>(&whole, 1),
                            NumberDisplayFit::Cut::KeepStart);
        if (m_DisplayFit.IsShortForm())
            SetEditorShortForm(m_DisplayFit.GetShown(), whole);
        else
            SetEditorShortForm({}, {});
        SetEditorRestLead(m_DisplayFit.GetShown(), m_DisplayFit.GetLeadPx());
    }
    return m_DisplayFit.GetShown();
}

inline void IntField::OnFocusChanged(bool focused)
{
    m_ShowsDisplayForm = !focused;
    TextFieldBase<int>::OnFocusChanged(focused);
}

inline void IntField::OnPostLayout()
{
    TextFieldBase<int>::OnPostLayout();
    if (!m_ShowsDisplayForm || IsMixed())
        return;
    const std::string display = FormatDisplay(GetValue());
    if (GetEditorText() != display)
        SetEditorText(display);
}

inline bool IntField::TryParseInt(const std::string& text, int& outValue)
{
    constexpr int64_t kMin = std::numeric_limits<int>::min();
    constexpr int64_t kMax = std::numeric_limits<int>::max();
    if (const std::optional<int64_t> whole = ParseInt(TrimWhitespaceView(text)))
    {
        outValue = static_cast<int>(std::clamp(*whole, kMin, kMax));
        return true;
    }
    double parsed = 0.0;
    if (!DoubleField::TryParseFloat(text, parsed))
        return false;
    const double rounded = std::round(parsed);
    outValue = static_cast<int>(std::clamp(rounded, static_cast<double>(kMin), static_cast<double>(kMax)));
    return true;
}

} // namespace GameEngine

