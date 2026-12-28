#include "Inspectors/Spline/PointList/SplinePointList.h"

#include "Components/Spline/SplineComponent.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/Spline/PointList/SplinePointFields.h"
#include "Logger/Logger.h"
#include "Spline/SplineData.h"
#include "Types/FormatNumber.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ListView.h"
#include "UI/StyleProperties.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kLayoutAssetPath = "UI/inspectors/SplinePointList/SplinePointList.uxml";
constexpr const char* kRowLayoutAssetPath = "UI/inspectors/SplinePointList/SplinePointRow.uxml";
constexpr std::string_view kNameId = "SplinePointRowName";
constexpr std::string_view kPositionId = "SplinePointRowPosition";
constexpr std::array<std::string_view, 2> kRowIds = {kNameId, kPositionId};
constexpr std::string_view kRowsId = "SplinePointListRows";
constexpr std::string_view kHeadingId = "SplinePointListHeading";
constexpr std::string_view kValuesId = "SplinePointListValues";
constexpr std::array<std::string_view, 3> kListIds = {kRowsId, kHeadingId, kValuesId};
constexpr const char* kNoPointText = "Select a point to edit or search its values.";
constexpr const char* kNoPointClass = "no-point";
constexpr float32 kRowHeight = 22.0f; // pixels, the height of .spline-point-row
constexpr int kMostRowsInView = 8;

std::string PointName(int32 point)
{
    return "Point " + std::to_string(point);
}

std::string LocationText(const Mathematics::Vector3& location)
{
    constexpr int kDecimals = 2; // centimeters
    return FormatFixedPlaces(location.x, kDecimals) + ", " + FormatFixedPlaces(location.y, kDecimals) + ", " +
           FormatFixedPlaces(location.z, kDecimals);
}

} // namespace

// The points as the list reads them. The id of a row is the point's index plus one: an id of zero is no row.
class SplinePointList::Rows final : public ListChangeTrackingProvider
{
  public:
    explicit Rows(const SplinePointTarget& target) : m_Target(target), m_Count(PointCount()) {}

    int GetItemCount() const override { return m_Count; }
    ListId GetItemId(int index) const override
    {
        return index >= 0 && index < m_Count ? static_cast<ListId>(index) + 1u : 0u;
    }
    float GetItemHeight(int) const override { return kRowHeight; }

    void ReportChange()
    {
        const int count = PointCount();
        if (count == m_Count)
        {
            MarkAllChanged();
            return;
        }
        m_Count = count;
        MarkStructureChanged();
    }

    void Bind(UIElement& row, int index) const
    {
        const GameEngine::Spline::SplineData* data = m_Target.Data();
        auto* name = dynamic_cast<Label*>(row.FindById(HashStringId(kNameId)));
        auto* position = dynamic_cast<Label*>(row.FindById(HashStringId(kPositionId)));
        if (!data || !name || !position || index < 0 || static_cast<size_t>(index) >= data->Points.size())
            return;
        const std::string location = LocationText(data->Points[static_cast<size_t>(index)].Position);
        name->SetText(PointName(index));
        position->SetText(location);
        row.SetTooltip("Location X, Y, Z (m): " + location);
    }

  private:
    int PointCount() const
    {
        const GameEngine::Spline::SplineData* data = m_Target.Data();
        return data ? static_cast<int>(data->Points.size()) : 0;
    }

    SplinePointTarget m_Target;
    int m_Count = 0;
};

SplinePointList::SplinePointList(const SplinePointTarget& target)
    : m_Target(target), m_Rows(std::make_unique<Rows>(target))
{
    AddClass("spline-point-column");
    std::unique_ptr<UIElement> layout = ControlLayoutLoader::Load(kLayoutAssetPath, kListIds);
    if (!layout)
        return;
    m_List = dynamic_cast<ListView*>(layout->FindById(HashStringId(kRowsId)));
    m_Heading = dynamic_cast<Label*>(layout->FindById(HashStringId(kHeadingId)));
    m_ValuesHost = layout->FindById(HashStringId(kValuesId));
    if (!m_List || !m_Heading)
    {
        Logger::Log::Error("SplinePointList: {} needs the ListView '{}' and the Label '{}'.", kLayoutAssetPath, kRowsId,
                           kHeadingId);
        m_List = nullptr;
        return;
    }
    SetUpRows();
    InspectorUI::AddControl(this, std::move(layout));
    ShowSelection();
    ListenToEdits();
}

void SplinePointList::SetUpRows()
{
    m_List->SetFocusable(true);
    m_List->InlineStyle().Set(
        Style::Height,
        StyleLength::Px(kRowHeight * static_cast<float32>(std::min(m_Rows->GetItemCount(), kMostRowsInView))));
    m_List->SetItemFactory(
        [](ListId, IListDataProvider*) { return ControlLayoutLoader::Load(kRowLayoutAssetPath, kRowIds); });
    m_List->SetItemBinder(
        [this](UIElement* row, ListId, int index, IListDataProvider*)
        {
            if (row)
                m_Rows->Bind(*row, index);
        });
    m_List->SetDataProvider(m_Rows.get());
    m_List->SetOnSelectionChanged(
        [this](ListId id)
        {
            if (id != 0 && static_cast<int32>(id - 1u) != m_Target.SelectedPoint())
                m_Target.Select(static_cast<uint32>(id - 1u));
        });
}

void SplinePointList::ListenToEdits()
{
    if (!m_Target.Notifications)
        return;
    m_Subscription = m_Target.Notifications->SubscribeComponentChanged(
        [this](const EditorChangeNotifications::ComponentChangedEvent& event)
        {
            using ChangeKind = EditorChangeNotifications::ChangeKind;
            if (event.world == m_Target.World && event.entity == m_Target.Entity &&
                event.componentType == ECS::GetComponentTypeId<Components::SplineComponent>() &&
                (event.kind == ChangeKind::Preview || event.kind == ChangeKind::Commit ||
                 event.kind == ChangeKind::UndoRedo))
            {
                OnSplineChanged();
            }
        });
}

SplinePointList::~SplinePointList()
{
    if (m_Subscription)
        m_Target.Notifications->Unsubscribe(m_Subscription);
}

void SplinePointList::ShowSelection()
{
    if (!m_List)
        return;
    const int32 point = m_Target.SelectedPoint();
    ShowHeading(point);
    ShowValues(point);
    if (point < 0)
        m_List->SetSelectedId(0);
    else if (m_List->GetSelectedId() != static_cast<ListId>(point) + 1u)
        m_List->SetSelectedIndex(point);
}

void SplinePointList::OnSplineChanged()
{
    m_Rows->ReportChange();
    if (m_Values)
        m_Values->Refresh();
}

void SplinePointList::ShowHeading(int32 point)
{
    if (point < 0)
    {
        m_Heading->SetText(kNoPointText);
        m_Heading->AddClass(kNoPointClass);
        return;
    }
    m_Heading->SetText(PointName(point));
    m_Heading->RemoveClass(kNoPointClass);
}

void SplinePointList::ShowValues(int32 point)
{
    if (point == m_ShownPoint)
        return;
    m_ShownPoint = point;
    // A label drag can hold pointers to the fields that go.
    InspectorDrag::FinalizeAndClearLabelDragState();
    m_ValuesHost->RemoveAllChildren();
    m_Values = nullptr;
    if (point < 0)
        return;
    m_Values = InspectorUI::AddControl(
        m_ValuesHost, std::make_unique<SplinePointFields>(m_Target, static_cast<uint32>(point)));
    InspectorDrag::AutoSetupDragForInspector(m_ValuesHost);
}

} // namespace GameEngine::Editor
