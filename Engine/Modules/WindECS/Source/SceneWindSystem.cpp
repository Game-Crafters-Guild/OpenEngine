#include "WindECS/Systems/SceneWindSystem.h"

#include "Components/Rendering/WindVolume.h"
#include "Components/SceneEntityTag.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Time.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "TerrainECS/TerrainRenderPublication.h"

namespace GameEngine::WindECS
{

void SceneWindSystem::Update(ECS::World& world, float32)
{
    // The frame: the active planet, or a flat world.
    Wind::WindFrame frame;
    const ECS::EntityHandle planet = TerrainECS::FindActivePlanet(world).Entity;
    if (const auto* transform = world.GetComponent<Components::WorldTransform>(planet))
        frame = Wind::WindFrame::Planet(transform->GetPosition(),
                                        world.GetComponent<Components::Terrain>(planet)->PlanetRadius);

    m_Publisher.Update(world, frame, Time::GetCumulativeSeconds());
}

namespace
{

// Gameplay reads the early publication. Refresh changes to the wind and planet after
// the hierarchy resolves their poses. Publishing at the same clock advances travel by zero.
struct WindSchedule
{
    SceneWindSystem System;
    ECS::ChangeGate Gate;
    size_t Structure = 0;
};

class WindStep : public ECS::ISystem
{
public:
    WindStep(std::shared_ptr<WindSchedule> state, bool afterHierarchy)
        : m_State(std::move(state)), m_AfterHierarchy(afterHierarchy) {}

    const char* GetName() const override { return m_AfterHierarchy ? "WindPoses" : "SceneWind"; }
    bool RequiresExclusiveUpdate() const override { return true; }

    void Update(ECS::World& world, float32 deltaTime) override
    {
        const auto version = world.GetGlobalSystemVersion();
        const auto structure = world.GetStructuralChangeVersion();
        if (m_AfterHierarchy && structure == m_State->Structure &&
            !world.Query<ECS::Read<Components::WindVolume>, ECS::Optional<Components::WorldTransform>,
                         ECS::Optional<Components::SceneEntityTag>>()
                 .ColumnChangedSince<Components::WindVolume, Components::WorldTransform, Components::SceneEntityTag>(
                     m_State->Gate) &&
            !world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>()
                 .ColumnChangedSince<Components::Terrain, Components::WorldTransform>(m_State->Gate))
            return;
        m_State->System.Update(world, deltaTime);
        m_State->Gate.LastRunVersion = version;
        m_State->Structure = structure;
    }

private:
    std::shared_ptr<WindSchedule> m_State;
    bool m_AfterHierarchy;
};

} // namespace

void AddWindSystemsToSchedule(ECS::SystemScheduleBuilder& schedule)
{
    const auto state = std::make_shared<WindSchedule>();
    schedule.Add<WindStep>("SceneWind", ECS::SystemPhase::Early, 0, {}, state, false);
    // Terrain feeds physics. The late hierarchy runs after physics, so wind must
    // use the initial hierarchy for this frame and take simulation edits next frame.
    schedule.Add<WindStep>("WindPoses", ECS::SystemPhase::Extraction, 1,
                           {"SceneWind", ECS::OptionalDependency("TransformHierarchy")}, state, true);
}

} // namespace GameEngine::WindECS
