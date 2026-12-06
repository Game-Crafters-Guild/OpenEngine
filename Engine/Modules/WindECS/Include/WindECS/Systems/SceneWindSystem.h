#pragma once

#include "Components/SceneWind.h"
#include "ECS/Systems.h"
#include "Mathematics/Vector3F64.h"
#include "Types/Types.h"
#include "Wind/WindQuery.h"

#include <optional>
#include <string>

namespace GameEngine::ECS
{
class SystemScheduleBuilder;
}

namespace GameEngine::WindECS
{

/// Builds the world's wind query once a frame, before any reader: the first SceneWind (the lowest entity
/// id) or the default wind, on the first planet terrain (the lowest entity id) or a flat world. The
/// gust pattern moves with the wind at height 0 on the animation clock (Time::GetCumulativeSeconds), the
/// clock the renderer's deformation uses, so the wind moves while the game is paused in the editor.
class SceneWindSystem : public ECS::ISystem
{
public:
    void Update(ECS::World& world, float32 deltaTime) override;
    const char* GetName() const override { return "SceneWind"; }
    // It sets the world's wind singleton, which every reader of the frame takes.
    bool RequiresExclusiveUpdate() const override { return true; }

private:
    // Meters the air has moved on the ground plane since the system first ran (world X and Z).
    Mathematics::Vector3F64 m_TravelMeters;
    std::optional<float64> m_LastClockSeconds;
    // The scene's SceneWind as last checked, the count of SceneWind entities then, and the settings and
    // the warning text the check gave. A warning is logged when its text changes.
    std::optional<Components::SceneWind> m_CheckedWind;
    uint32 m_CheckedWindCount = 0;
    Wind::WindSettings m_CheckedSettings;
    std::string m_LastProblems;
};

/// Adds SceneWindSystem to the schedule: Early phase, order 0, ahead of every reader of the wind.
void AddWindSystemsToSchedule(ECS::SystemScheduleBuilder& schedule);

/// The wind of `world` for this frame, as SceneWindSystem built it at the start of the frame. A world the
/// system has not run on has the default wind on a flat world. Read it after SceneWindSystem: a system
/// that reads the wind declares a dependency on "SceneWind".
Wind::WindQuery SceneWindQuery(const ECS::World& world);

} // namespace GameEngine::WindECS
