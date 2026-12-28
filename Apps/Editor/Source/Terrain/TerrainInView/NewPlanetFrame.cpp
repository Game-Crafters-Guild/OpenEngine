#include "Terrain/TerrainInView/NewPlanetFrame.h"

#include "Components/Terrain/Terrain.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "SceneView/SceneViewFraming.h"

#include <algorithm>

namespace GameEngine::Editor
{

NewPlanetFrame::NewPlanetFrame(ECS::EntityHandle planet, const SceneViewCameraPose& pose,
                               std::span<const ECS::EntityHandle> selection)
    : m_Planet(planet), m_Pose(pose), m_Selection(selection.begin(), selection.end())
{
}

std::optional<NewPlanetFrame> NewPlanetFrame::Start(ECS::World& world, ECS::EntityHandle terrain,
                                                    const SceneViewCameraPose& pose,
                                                    std::span<const ECS::EntityHandle> selection)
{
    if (!terrain.IsValid() || !world.IsValid(terrain))
        return std::nullopt;
    const auto* component = world.GetComponent<Components::Terrain>(terrain);
    if (!component || component->Domain != Components::TerrainDomain::Spherical)
        return std::nullopt;
    return NewPlanetFrame(terrain, pose, selection);
}

NewPlanetFrame::Step NewPlanetFrame::Advance(const SceneViewCameraPose& pose,
                                             std::span<const ECS::EntityHandle> selection) const
{
    if (!SameCameraPlacement(pose, m_Pose))
        return Step::Drop;
    if (selection.size() == 1 && selection.front() == m_Planet)
        return Step::Frame;
    // An empty selection is a step on the way to the planet's selection, not another entity.
    return selection.empty() || std::ranges::equal(selection, m_Selection) ? Step::Wait : Step::Drop;
}

} // namespace GameEngine::Editor
