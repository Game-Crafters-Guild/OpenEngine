#pragma once

#include "UI/UIElement.h"

#include <functional>
#include <optional>

namespace GameEngine
{

/// An Inspector row of a caption and a three-axis field. It has the class `inspector-row-stacked` (the field under the
/// caption) while its width cannot hold the caption by its rule and the field's widest short forms beside it
/// (RealVector3Field::WidthToShowEveryShortForm). Only the width decides; a long value under 1000 can show cut.
class Vector3Row final : public UIElement
{
public:
    /// `caption` is the element beside the field (a label cell or a label), `fieldCell` the element that holds the
    /// field (the field itself when the row holds it directly).
    template <typename TField>
    void Bind(UIElement* caption, UIElement* fieldCell, TField* field)
    {
        m_Caption = caption;
        m_FieldCell = fieldCell;
        m_Field = field;
        m_WidthToShowEveryShortForm = [field]() { return field->WidthToShowEveryShortForm(); };
    }

    void OnPostLayout() override;

private:
    float CaptionWidthBeside(float rowWidth) const;
    float SpaceAroundFieldBeside() const;

    UIElement* m_Caption = nullptr;
    UIElement* m_FieldCell = nullptr;
    UIElement* m_Field = nullptr;
    std::function<std::optional<float>()> m_WidthToShowEveryShortForm;
    bool m_Stacked = false;
};

} // namespace GameEngine
