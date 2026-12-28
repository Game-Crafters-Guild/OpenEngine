#include "Inspectors/Spline/PointList/SplinePointSection.h"

#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/Spline/PointList/SplinePointList.h"
#include "SceneView/SplineTool/SplineTool.h"
#include "Spline/SplineData.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/UIEvents.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kStyleAssetPath = "UI/inspectors/SplinePointList/SplinePointList.css";
constexpr const char* kStepsLayoutAssetPath = "UI/inspectors/SplinePointList/SplinePointSteps.uxml";
constexpr const char* kFoldoutLayoutAssetPath = "UI/inspectors/SplinePointList/SplinePointFoldout.uxml";
constexpr std::string_view kPreviousId = "SplinePointPrevious";
constexpr std::string_view kNextId = "SplinePointNext";
constexpr std::string_view kIndexId = "SplinePointIndex";
constexpr std::string_view kLastId = "SplinePointLast";
constexpr std::array<std::string_view, 4> kStepIds = {kPreviousId, kNextId, kIndexId, kLastId};

} // namespace

SplinePointSection::SplinePointSection(const SplinePointTarget& target, std::function<void()> rowsChanged)
    : m_Target(target), m_RowsChanged(std::move(rowsChanged)),
      m_State(SceneTools::AcquireSplineInteractionState(*target.World))
{
    AddClass("spline-point-column");
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    AddStepRow();
    AddFoldout();
    ShowSelection();
    m_SelectionChanged = m_State->SelectionChanged().Subscribe([this] { OnSelectionChanged(); });
}

void SplinePointSection::AddStepRow()
{
    std::unique_ptr<UIElement> steps = ControlLayoutLoader::Load(kStepsLayoutAssetPath, kStepIds);
    if (!steps)
        return;
    UIElement* previous = steps->FindById(HashStringId(kPreviousId));
    previous->SetTooltip("Select previous spline point");
    previous->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { Step(-1); });
    UIElement* next = steps->FindById(HashStringId(kNextId));
    next->SetTooltip("Select next spline point");
    next->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { Step(1); });
    m_Last = dynamic_cast<Label*>(steps->FindById(HashStringId(kLastId)));
    m_Index = dynamic_cast<IntField*>(steps->FindById(HashStringId(kIndexId)));
    if (m_Index)
    {
        m_Index->SetTooltip("Type the number of a point to select it");
        m_Index->SetOnCommit([this] { SelectTypedPoint(); });
    }

    UIElement* row = InspectorUI::AddRow(this);
    Label* label = InspectorUI::AddLabel(
        row, "Selected Point", "The point that is selected in the Scene View. Step to the next one or type its number");
    // A drag of a row's label writes the number without the commit that selects the point.
    label->AddClass("inspector-label-no-drag");
    InspectorUI::AddControl(InspectorUI::AddFieldContainer(row), std::move(steps));
}

void SplinePointSection::AddFoldout()
{
    std::unique_ptr<UIElement> layout = ControlLayoutLoader::Load(kFoldoutLayoutAssetPath, {});
    m_Foldout = dynamic_cast<Foldout*>(layout.get());
    if (!m_Foldout)
        return;
    m_Foldout->SetTitle("Control Points (" + std::to_string(PointCount()) + ")");
    m_Foldout->SetLazyContentBuilder(
        [this](UIElement* content)
        { m_List = InspectorUI::AddControl(content, std::make_unique<SplinePointList>(m_Target)); });
    InspectorUI::AddControl(this, std::move(layout));
}

void SplinePointSection::Step(int32 direction)
{
    const int32 count = static_cast<int32>(PointCount());
    if (count == 0)
        return;
    const int32 current = m_Target.SelectedPoint();
    const int32 first = direction < 0 ? count - 1 : 0;
    m_Target.Select(static_cast<uint32>(current < 0 ? first : (current + direction + count) % count));
}

void SplinePointSection::SelectTypedPoint()
{
    // The edit also ends when this section goes away with the number still typed: a posted action is dropped then.
    PostAction(
        [this, point = static_cast<uint32>(m_Index->GetValue())]
        {
            if (point < PointCount())
                m_Target.Select(point);
        });
}

void SplinePointSection::OnSelectionChanged()
{
    // Handlers of this event still run on the elements that change here, so the change waits for the end of the event.
    if (UIElement::IsInEventDispatch())
        PostAction([this] { FollowSelection(); });
    else
        FollowSelection();
}

void SplinePointSection::FollowSelection()
{
    // A press on the selected knot raises the event too, and the refresh of the Inspector goes over all its rows.
    const int32 shown = ShownPoint();
    const bool expanded = IsListOpen();
    ShowSelection();
    // A search that matches the title opens the foldout again.
    if (m_RowsChanged && (ShownPoint() != shown || IsListOpen() != expanded))
        m_RowsChanged();
}

void SplinePointSection::ShowSelection()
{
    const int32 selected = m_Target.SelectedPoint();
    const int last = std::max(static_cast<int>(PointCount()) - 1, 0);
    if (m_Last)
        m_Last->SetText("/ " + std::to_string(last));
    if (m_Index)
    {
        const int shown = std::max(selected, 0);
        m_Index->SetRange(0, last);
        m_Index->SetEmptyValues(shown, shown);
        m_Index->SetValueWithoutNotify(shown);
        if (selected < 0)
            m_Index->SetMixed();
    }
    if (m_Foldout)
        m_Foldout->SetExpanded(selected >= 0);
    if (m_List)
        m_List->ShowSelection();
}

int32 SplinePointSection::ShownPoint() const
{
    return m_List ? m_List->ShownPoint() : -1;
}

bool SplinePointSection::IsListOpen() const
{
    return m_Foldout && m_Foldout->IsExpanded();
}

uint32 SplinePointSection::PointCount() const
{
    const GameEngine::Spline::SplineData* data = m_Target.Data();
    return data ? static_cast<uint32>(data->Points.size()) : 0u;
}

} // namespace GameEngine::Editor
