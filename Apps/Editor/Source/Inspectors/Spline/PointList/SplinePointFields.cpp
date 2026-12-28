#include "Inspectors/Spline/PointList/SplinePointFields.h"

#include "Components/Spline/SplineComponent.h"
#include "ECS/ECSTemplates.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Spline/SplineData.h"
#include "Spline/SplineTypes.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/UIEvents.h"
#include "UndoRedo/Spline/SplinePointEdits.h"
#include "UndoRedo/Spline/SplineUndoHelpers.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace GameEngine::Editor
{

using GameEngine::Spline::SplineControlPoint;
using GameEngine::Spline::SplineData;
using Mathematics::Vector3;

namespace
{

constexpr const char* kDeleteLayoutAssetPath = "UI/inspectors/SplinePointList/SplinePointDelete.uxml";
constexpr float32 kMinimumRadius = 0.1f;

// The edit of one value of one point. A drag or typing previews it, and its end commits it as one undo step.
template <typename Value>
class PointValueEdit
{
  public:
    using Setter = void (*)(SplineControlPoint& point, const Value& value);

    PointValueEdit(const SplinePointTarget& target, uint32 point, const char* valueName, Setter set)
        : m_Target(target), m_Point(point), m_Set(set),
          m_StepName("Change Spline Point " + std::string(valueName) + " [" + std::to_string(point) + "]")
    {
    }

    void Preview(const Value& value)
    {
        if (!m_Target.Splines)
            return;
        if (!m_Edit && m_Target.Undo)
        {
            UndoRedoService::InteractiveEdit edit = m_Target.Undo->BeginInteractiveEdit(
                m_StepName,
                SplineUndo::MakeSplineEditableSnapshotTarget(m_Target.Splines, m_Target.Spline, m_Target.World,
                                                             m_Target.Entity, m_Target.Notifications));
            if (!edit)
                return;
            m_Edit.emplace(std::move(edit));
        }
        if (!Write(value))
            return;
        if (IsEditing())
        {
            m_Edit->Preview([splines = m_Target.Splines, spline = m_Target.Spline] { splines->RebuildCache(spline); });
        }
        else if (m_Target.Notifications)
        {
            m_Target.Notifications->NotifyComponentChange<Components::SplineComponent>(
                m_Target.World, m_Target.Entity, EditorChangeNotifications::ChangeKind::Preview);
        }
    }

    void Commit(const Value& value)
    {
        if (!m_Target.Data())
            return;
        if (IsEditing())
        {
            Write(value);
            m_Edit->Commit();
            m_Edit.reset();
            return;
        }
        SplineUndo::CommitSplineDataOneShot(m_Target.Splines, m_Target.Spline, m_Target.World, m_Target.Entity,
                                            m_Target.Notifications, m_Target.Undo, m_StepName,
                                            [this, &value](SplineData* data) { Set(*data, value); });
    }

  private:
    bool IsEditing() const { return m_Edit.has_value() && static_cast<bool>(*m_Edit); }

    void Set(SplineData& data, const Value& value) const
    {
        if (m_Point < data.Points.size())
            m_Set(data.Points[m_Point], value);
    }

    bool Write(const Value& value)
    {
        SplineData* data = m_Target.Data();
        if (!data)
            return false;
        Set(*data, value);
        data->MarkDirty();
        m_Target.Splines->RebuildCache(m_Target.Spline);
        return true;
    }

    SplinePointTarget m_Target;
    uint32 m_Point = 0;
    Setter m_Set = nullptr;
    std::string m_StepName;
    std::optional<UndoRedoService::InteractiveEdit> m_Edit;
};

Rendering::Vector3 ToField(const Vector3& value)
{
    return Rendering::Vector3(value.x, value.y, value.z);
}

Vector3 FromField(const Rendering::Vector3& value)
{
    return Vector3(value.x, value.y, value.z);
}

Vector3Field* AddVectorRow(UIElement& parent, const char* label, const char* tooltip, const Vector3& value,
                           const Vector3& resetValue, std::shared_ptr<PointValueEdit<Vector3>> edit)
{
    std::string id = "SplinePoint." + std::string(label);
    std::erase(id, ' ');
    Vector3Field* added = InspectorUI::AddVector3FieldRow(&parent, label, tooltip, id, ToField(value)).Field;
    added->AddClass("spline-point-vector");
    added->SetDefaultValue(ToField(resetValue));
    added->SetOnValueChanging([edit](const Rendering::Vector3& changed) { edit->Preview(FromField(changed)); });
    added->SetOnValueChanged([edit](const Rendering::Vector3& changed) { edit->Commit(FromField(changed)); });
    return added;
}

FloatField* AddFloatRow(UIElement& parent, const char* label, const char* tooltip, float32 value, float32 resetValue,
                        std::shared_ptr<PointValueEdit<float32>> edit)
{
    return InspectorDrag::AddFloatRowWithDrag(
        &parent, label, value, [edit](float32 changed) { edit->Preview(changed); },
        [edit](float32 changed) { edit->Commit(changed); }, resetValue, tooltip);
}

// Indents the label of each value row (SplinePointList.css).
void IndentLabels(const UIElement& fields)
{
    for (const auto& row : fields.GetChildren())
    {
        if (UIElement* label = InspectorUI::RowLabel(row.get()))
            label->GetParent()->AddClass("spline-point-value-label");
    }
}

// Deletes one control point as one undo step, with whatever the recipes on this spline re-address because the points
// after it moved down.
void DeletePointAsOneStep(const SplinePointTarget& target, uint32 point)
{
    const uint32 countBefore = static_cast<uint32>(target.Data()->Points.size());
    if (target.Undo)
        target.Undo->BeginCompound("Delete Spline Point");
    SplineUndo::CommitSplineDataOneShot(target.Splines, target.Spline, target.World, target.Entity,
                                        target.Notifications, target.Undo, "Delete Spline Point",
                                        [point](SplineData* data) { (void)data->RemovePoint(point); });
    const SplineData* after = target.Data();
    const uint32 removed[1] = {point};
    const SplinePointRenumbering renumbering =
        SplinePointRenumbering::Removed(countBefore, removed, after && after->IsEffectivelyClosed());
    SplinePointEdited().Invoke({target.World, target.Entity, target.Undo, target.Notifications, &renumbering});
    if (target.Undo)
        target.Undo->EndCompound();
}

} // namespace

SplinePointFields::SplinePointFields(const SplinePointTarget& target, uint32 point) : m_Target(target), m_Point(point)
{
    AddClass("spline-point-column");
    const SplineData* data = m_Target.Data();
    if (!data || point >= data->Points.size())
        return;
    const SplineControlPoint& shown = data->Points[point];
    const auto vectorEdit = [this](const char* valueName, PointValueEdit<Vector3>::Setter set)
    { return std::make_shared<PointValueEdit<Vector3>>(m_Target, m_Point, valueName, set); };
    const auto floatEdit = [this](const char* valueName, PointValueEdit<float32>::Setter set)
    { return std::make_shared<PointValueEdit<float32>>(m_Target, m_Point, valueName, set); };

    m_Location = AddVectorRow(*this, "Location", "Spline point location", shown.Position, shown.Position,
                              vectorEdit("Location", [](SplineControlPoint& edited, const Vector3& value)
                                         { edited.Position = value; }));
    m_Rotation = AddVectorRow(*this, "Rotation", "Spline point authored Euler rotation in degrees", shown.Rotation,
                              Vector3(0.0f, 0.0f, 0.0f),
                              vectorEdit("Rotation", [](SplineControlPoint& edited, const Vector3& value)
                                         { edited.Rotation = value; }));
    m_Scale = AddVectorRow(*this, "Scale", "Spline point authored XYZ scale", shown.Scale, Vector3(1.0f, 1.0f, 1.0f),
                           vectorEdit("Scale", [](SplineControlPoint& edited, const Vector3& value)
                                      { edited.Scale = value; }));
    if (data->Type == GameEngine::Spline::SplineType::CubicBezier)
    {
        m_TangentIn = AddVectorRow(*this, "Arrive Tangent", "Incoming Bezier tangent offset", shown.TangentIn,
                                   Vector3(0.0f, 0.0f, 0.0f),
                                   vectorEdit("Arrive Tangent", [](SplineControlPoint& edited, const Vector3& value)
                                              { edited.TangentIn = value; }));
        m_TangentOut = AddVectorRow(*this, "Leave Tangent", "Outgoing Bezier tangent offset", shown.TangentOut,
                                    Vector3(0.0f, 0.0f, 0.0f),
                                    vectorEdit("Leave Tangent", [](SplineControlPoint& edited, const Vector3& value)
                                               { edited.TangentOut = value; }));
    }
    m_Radius = AddFloatRow(*this, "Radius", nullptr, shown.Radius, shown.Radius,
                           floatEdit("Radius", [](SplineControlPoint& edited, const float32& value)
                                     { edited.Radius = std::max(kMinimumRadius, value); }));
    m_Roll = AddFloatRow(*this, "Roll", "Bank angle in radians around the spline forward axis", shown.Roll, 0.0f,
                         floatEdit("Roll", [](SplineControlPoint& edited, const float32& value)
                                   { edited.Roll = value; }));
    AddDeleteRow(data->Points.size() > SplineData::kMinPointCount);
    IndentLabels(*this);
}

void SplinePointFields::Refresh()
{
    const SplineData* data = m_Target.Data();
    if (!data || m_Point >= data->Points.size() || !m_Location)
        return;
    const SplineControlPoint& shown = data->Points[m_Point];
    m_Location->SetValue(ToField(shown.Position));
    m_Rotation->SetValue(ToField(shown.Rotation));
    m_Scale->SetValue(ToField(shown.Scale));
    if (m_TangentIn)
    {
        m_TangentIn->SetValue(ToField(shown.TangentIn));
        m_TangentOut->SetValue(ToField(shown.TangentOut));
    }
    m_Radius->SetValue(shown.Radius);
    m_Roll->SetValue(shown.Roll);
}

void SplinePointFields::AddDeleteRow(bool canDelete)
{
    UIElement* row = InspectorUI::AddRow(this);
    row->AddClass("spline-point-delete-row");
    InspectorUI::AddLabel(row, "Remove", "Erase this control point from the spline");
    std::unique_ptr<UIElement> button = ControlLayoutLoader::Load(kDeleteLayoutAssetPath, {});
    if (!button)
        return;
    button->SetEnabled(canDelete);
    button->SetTooltip(canDelete ? "Delete this control point"
                                 : "A spline keeps at least two points - delete the entity instead");
    button->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { DeletePoint(); });
    InspectorUI::AddControl(InspectorUI::AddFieldContainer(row), std::move(button));
}

void SplinePointFields::DeletePoint()
{
    const SplineData* data = m_Target.Data();
    if (!data || m_Point >= data->Points.size() || data->Points.size() <= SplineData::kMinPointCount)
        return;
    // The section is built again at the end, which deletes this element: read no member after that call.
    const SplinePointTarget target = m_Target;
    const uint32 point = m_Point;
    DeletePointAsOneStep(target, point);
    // The selection stays on a real point: the one that took this index, or the new last point.
    if (const SplineData* left = target.Data(); left && !left->Points.empty())
        target.Select(std::min(point, static_cast<uint32>(left->Points.size()) - 1u));
    target.RebuildSection();
}

} // namespace GameEngine::Editor
