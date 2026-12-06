#include "WindECS/Systems/SceneWindSystem.h"

#include "Components/SceneWind.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Time.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Wind/WindFrame.h"
#include "Wind/WindSettings.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <string>
#include <type_traits>

namespace GameEngine::Components
{

// The world's wind for this frame, a singleton that SceneWindSystem sets and SceneWindQuery reads.
struct SceneWindState
{
    Wind::WindQuery Query;
};

static_assert(std::is_trivially_copyable_v<SceneWindState>);

} // namespace GameEngine::Components

namespace GameEngine::ECS
{
GE_INSTANTIATE_ENGINE_COMPONENT(Components::SceneWindState);
} // namespace GameEngine::ECS

namespace GameEngine::WindECS
{

namespace
{

static_assert(Components::kMaxSceneWindLayers == Wind::kMaxWindLayers);

constexpr float32 kDegreesInATurn = 360.0f;

// `value` when it is finite and inside [low, high]; otherwise the nearest bound, or `fallback` when it
// is not finite. A value that is replaced adds its field and the fix to `problems`.
float32 CheckedValue(float32 value, float32 low, float32 high, float32 fallback, const char* field,
                     std::string& problems)
{
    if (std::isfinite(value) && value >= low && value <= high)
        return value;
    const float32 used = std::isfinite(value) ? std::clamp(value, low, high) : fallback;
    problems += std::format(" {} is {}, so the wind uses {}: set it from {} to {}.", field, value, used, low, high);
    return used;
}

// `value` when it is finite; otherwise `fallback`, and its field and the fix go to `problems`.
float32 FiniteValue(float32 value, float32 fallback, const char* field, std::string& problems)
{
    if (std::isfinite(value))
        return value;
    problems += std::format(" {} is {}, so the wind uses {}: set it to a number.", field, value, fallback);
    return fallback;
}

// A direction in degrees, wrapped into [0, 360). A value that is not finite gives `fallback`.
float32 CheckedDirection(float32 degrees, float32 fallback, const char* field, std::string& problems)
{
    return Math::Wrap(FiniteValue(degrees, fallback, field, problems), kDegreesInATurn);
}

// The settings of `wind`, each value checked against its range.
Wind::WindSettings SettingsOf(const Components::SceneWind& wind, std::string& problems)
{
    const Wind::WindSettings defaults;
    Wind::WindSettings settings;
    settings.BlowsTowardDegrees =
        CheckedDirection(wind.BlowsToward, defaults.BlowsTowardDegrees, "BlowsToward", problems);
    settings.SpeedMetersPerSecond =
        CheckedValue(wind.Speed, 0.0f, Components::kSceneWindMaxSpeed, 0.0f, "Speed", problems);
    settings.Gustiness = CheckedValue(wind.Gustiness, 0.0f, 1.0f, defaults.Gustiness, "Gustiness", problems);
    settings.GustSizeMeters = CheckedValue(wind.GustSize, Components::kSceneWindMinGustSize,
                                           Components::kSceneWindMaxGustSize, defaults.GustSizeMeters, "GustSize",
                                           problems);
    settings.GustSeed = FiniteValue(wind.GustSeed, defaults.GustSeed, "GustSeed", problems);
    settings.LayerCount = std::min(wind.LayerCount, Wind::kMaxWindLayers);
    if (wind.LayerCount > Wind::kMaxWindLayers)
        problems += std::format(" LayerCount is {}, so the wind uses {}: set it from 0 to {}.", wind.LayerCount,
                                Wind::kMaxWindLayers, Wind::kMaxWindLayers);
    for (uint32 index = 0; index < settings.LayerCount; ++index)
    {
        const Components::SceneWindLayer& layer = wind.Layers[index];
        settings.Layers[index].HeightMeters = FiniteValue(layer.Height, 0.0f, "a layer's Height", problems);
        settings.Layers[index].BlowsTowardDegrees =
            CheckedDirection(layer.BlowsToward, 0.0f, "a layer's BlowsToward", problems);
        settings.Layers[index].SpeedMetersPerSecond =
            CheckedValue(layer.Speed, 0.0f, Components::kSceneWindMaxSpeed, 0.0f, "a layer's Speed", problems);
    }
    return settings;
}

} // namespace

void SceneWindSystem::Update(ECS::World& world, float32)
{
    // The scene's wind: the SceneWind of the lowest entity handle, so the choice does not depend on storage order.
    const Components::SceneWind* sceneWind = nullptr;
    ECS::EntityHandle sceneWindEntity;
    uint32 sceneWindCount = 0;
    world.Query<ECS::Read<Components::SceneWind>>().Each(
        [&sceneWind, &sceneWindEntity, &sceneWindCount](ECS::EntityHandle entity, const Components::SceneWind& wind)
        {
            ++sceneWindCount;
            if (sceneWind == nullptr || entity < sceneWindEntity)
            {
                sceneWind = &wind;
                sceneWindEntity = entity;
            }
        });

    // The values are checked, and the warning text made, only when the SceneWind or the count of SceneWinds differs from the last check.
    const bool checked = sceneWind && m_CheckedWind && m_CheckedWindCount == sceneWindCount &&
                         std::memcmp(&*m_CheckedWind, sceneWind, sizeof(Components::SceneWind)) == 0;
    if (!sceneWind)
    {
        m_CheckedWind.reset();
        m_CheckedSettings = Wind::WindSettings{};
        m_LastProblems.clear();
    }
    else if (!checked)
    {
        std::string problems;
        m_CheckedSettings = SettingsOf(*sceneWind, problems);
        if (sceneWindCount > 1u)
            problems += std::format(" {} entities hold a SceneWind and entity {} applies: remove the others.",
                                    sceneWindCount, sceneWindEntity.ToString());
        if (!problems.empty() && problems != m_LastProblems)
            Logger::Log::Warning("SceneWind on entity {}:{}", sceneWindEntity.ToString(), problems);
        m_LastProblems = std::move(problems);
        m_CheckedWind = *sceneWind;
        m_CheckedWindCount = sceneWindCount;
    }
    const Wind::WindSettings& settings = m_CheckedSettings;

    // The frame: the planet of the lowest entity handle, or a flat world.
    Wind::WindFrame frame;
    ECS::EntityHandle planetEntity;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [&frame, &planetEntity](ECS::EntityHandle entity, const Components::Terrain& terrain,
                                const Components::WorldTransform& transform)
        {
            if (terrain.Domain != Components::TerrainDomain::Spherical || (frame.IsPlanet() && planetEntity < entity))
                return;
            frame = Wind::WindFrame::Planet(transform.GetPosition(), terrain.PlanetRadius);
            planetEntity = entity;
        });

    // The air moves on the animation clock, whose step is capped, so a stall does not jump the gusts.
    const float64 clockSeconds = Time::GetCumulativeSeconds();
    const float64 stepSeconds = m_LastClockSeconds ? std::max(clockSeconds - *m_LastClockSeconds, 0.0) : 0.0;
    m_LastClockSeconds = clockSeconds;
    m_TravelMeters = m_TravelMeters + Mathematics::Vector3F64(settings.GroundVelocity()) * stepSeconds;

    world.SetSingleton(Components::SceneWindState{Wind::WindQuery(settings, frame, m_TravelMeters)});
}

void AddWindSystemsToSchedule(ECS::SystemScheduleBuilder& schedule)
{
    schedule.Add<SceneWindSystem>("SceneWind", ECS::SystemPhase::Early, 0, {});
}

Wind::WindQuery SceneWindQuery(const ECS::World& world)
{
    const Components::SceneWindState* state = world.GetSingleton<Components::SceneWindState>();
    return state ? state->Query : Wind::WindQuery{};
}

} // namespace GameEngine::WindECS
