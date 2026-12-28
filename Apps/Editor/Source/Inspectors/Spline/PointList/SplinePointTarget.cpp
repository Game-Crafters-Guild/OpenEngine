#include "Inspectors/Spline/PointList/SplinePointTarget.h"

#include "Components/Spline/SplineComponent.h"
#include "EditorChangeNotifications.h"
#include "SceneView/SplineTool/SplineTool.h"
#include "Spline/SplineData.h"

namespace GameEngine::Editor
{

GameEngine::Spline::SplineData* SplinePointTarget::Data() const
{
    return Splines ? Splines->GetSplineData(Spline) : nullptr;
}

void SplinePointTarget::Select(uint32 point) const
{
    const auto state = SceneTools::AcquireSplineInteractionState(*World);
    auto& selection = state->Selection();
    const int32 index = static_cast<int32>(point);
    selection.Entity = Entity;
    selection.PointIndex = index;
    selection.Kind = 1;
    selection.KnotIndices = {index};
    selection.Controls = {{Entity, index, 1}};
    state->SelectionChanged().Invoke();
}

int32 SplinePointTarget::SelectedPoint() const
{
    const auto state = SceneTools::AcquireSplineInteractionState(*World);
    auto& selection = state->Selection();
    int32 index = -1;
    if (!selection.Controls.empty())
    {
        const auto& active = selection.Controls.back();
        if (active.Entity == Entity && active.Kind != 0)
            index = active.PointIndex;
    }
    else if (selection.Entity == Entity && selection.Kind != 0)
    {
        index = selection.PointIndex;
    }

    const GameEngine::Spline::SplineData* data = Data();
    if (!data || index < 0 || static_cast<size_t>(index) >= data->Points.size())
        return -1;
    return index;
}

void SplinePointTarget::RebuildSection() const
{
    if (!Notifications)
        return;
    EditorChangeNotifications::ComponentChangedEvent rebuild{};
    rebuild.world = World;
    rebuild.entity = Entity;
    rebuild.componentType = ECS::GetComponentTypeId<Components::SplineComponent>();
    rebuild.kind = EditorChangeNotifications::ChangeKind::InspectorRebuild;
    Notifications->NotifyComponentChanged(rebuild);
}

} // namespace GameEngine::Editor
