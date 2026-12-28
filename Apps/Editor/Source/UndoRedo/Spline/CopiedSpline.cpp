#include "UndoRedo/Spline/CopiedSpline.h"

#include "Components/Spline/SplineComponent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "UndoRedo/Spline/SplineUndoHelpers.h"

namespace GameEngine::Editor
{
namespace
{
SplineECS::SplineHandle SplineOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* component = world.GetComponent<Components::SplineComponent>(entity);
    return component ? SplineECS::SplineHandle{component->SplineDataIndex, component->SplineDataGeneration}
                     : SplineECS::SplineHandle{};
}
} // namespace

CopiedSpline CopiedSpline::Of(const ECS::World& world, ECS::EntityHandle entity)
{
    CopiedSpline copied;
    const auto* component = world.GetComponent<Components::SplineComponent>(entity);
    const Spline::SplineData withoutPoints;
    // SplineExtractionSystem gives a new component its spline, and it passes over an object that is switched off.
    if (component && component->SplineDataIndex == 0 && component->SplineDataGeneration == 0)
        (void)SplineUndo::EncodeSplineConfig(&withoutPoints, copied.Config);
    else if (const SplineECS::SplineService* splines = SplineECS::SplineService::TryGet())
        (void)SplineUndo::EncodeSplineConfig(splines->GetSplineData(SplineOf(world, entity)), copied.Config);
    return copied;
}

bool CopiedSpline::IsReadable() const
{
    Spline::SplineData spline;
    return SplineUndo::DecodeSplineConfig(Config, spline);
}

void CopiedSpline::WriteTo(ECS::World& world, ECS::EntityHandle entity) const
{
    SplineECS::SplineService* splines = SplineECS::SplineService::TryGet();
    const auto* present = world.GetComponent<Components::SplineComponent>(entity);
    if (IsEmpty() || !splines || !present)
        return;
    SplineECS::SplineHandle spline = SplineOf(world, entity);
    if (!splines->IsValid(spline))
    {
        Components::SplineComponent component = *present;
        spline = splines->CreateSpline();
        component.SplineDataIndex = spline.Index();
        component.SplineDataGeneration = spline.Generation();
        world.AddComponentImmediate(entity, component);
    }
    (void)SplineUndo::RestoreSplineConfig(splines, spline, Config);
}

} // namespace GameEngine::Editor
