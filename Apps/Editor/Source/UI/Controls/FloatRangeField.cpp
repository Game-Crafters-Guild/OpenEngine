#include "UI/Controls/FloatRangeField.h"

#include "Inspectors/InspectorDragHelpers.h"
#include "Logger/Logger.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/FloatField.h"
#include "UI/Registration/ElementRegistration.h"

#include <memory>
#include <utility>

namespace GameEngine::EditorUI
{
namespace
{

constexpr const char* kLayoutAssetPath = "UI/controls/FloatRangeField/FloatRangeField.uxml";
constexpr const char* kStyleAssetPath = "UI/controls/FloatRangeField/FloatRangeField.css";

} // namespace

FloatRangeField::FloatRangeField()
{
    AddClass("float-range-field");
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");

    std::unique_ptr<UIElement> group = Editor::ControlLayoutLoader::Load(kLayoutAssetPath, {});
    if (!group)
        return;
    m_First = dynamic_cast<FloatField*>(InspectorDrag::FindChildByClass(group.get(), "float-range-field-first"));
    m_Second = dynamic_cast<FloatField*>(InspectorDrag::FindChildByClass(group.get(), "float-range-field-second"));
    if (!m_First || !m_Second)
    {
        Logger::Log::Error("FloatRangeField: {} needs the float-range-field-first and float-range-field-second "
                           "FloatFields.",
                           kLayoutAssetPath);
        m_First = nullptr;
        m_Second = nullptr;
        return;
    }
    for (FloatField* field : {m_First, m_Second})
        field->EnableDragToChange();
    m_First->SetOnValueChanging([this](const float& first) { Report(m_OnRangeChanging, first, m_Second->GetValue()); });
    m_First->SetOnValueChanged([this](const float& first) { Report(m_OnRangeChanged, first, m_Second->GetValue()); });
    m_Second->SetOnValueChanging([this](const float& second) { Report(m_OnRangeChanging, m_First->GetValue(), second); });
    m_Second->SetOnValueChanged([this](const float& second) { Report(m_OnRangeChanged, m_First->GetValue(), second); });
    AddChild(std::move(group));
}

void FloatRangeField::SetRange(float first, float second)
{
    if (!m_First || !m_Second)
        return;
    m_First->SetValueWithoutNotify(first);
    m_Second->SetValueWithoutNotify(second);
}

void FloatRangeField::SetOnRangeChanging(RangeHandler handler)
{
    m_OnRangeChanging = std::move(handler);
}

void FloatRangeField::SetOnRangeChanged(RangeHandler handler)
{
    m_OnRangeChanged = std::move(handler);
}

void FloatRangeField::Report(const RangeHandler& handler, float first, float second) const
{
    if (handler)
        handler(first, second);
}

} // namespace GameEngine::EditorUI

namespace RegisterFloatRangeField
{
static auto s_RegisterFloatRangeField =
    GameEngine::UIRegistration::RegisterWithFactory<GameEngine::EditorUI::FloatRangeField>(
        "FloatRangeField", []() { return std::make_unique<GameEngine::EditorUI::FloatRangeField>(); });
}
