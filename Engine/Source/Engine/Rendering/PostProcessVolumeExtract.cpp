#include "Engine/Rendering/PostProcessVolumeExtract.h"

#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"

namespace GameEngine {
namespace Engine {
namespace Renderer {
namespace {

struct WorldTimeOfDayState
{
    float hours = 12.0f;
    Components::SkyScalarDayKeys dayKeyTimesHours{0.0f, 6.0f, 12.0f, 18.0f};
};

WorldTimeOfDayState FindWorldTimeOfDayState(GameEngine::ECS::World& world)
{
    WorldTimeOfDayState state{};
    bool found = false;
    world.Query<
             GameEngine::ECS::Read<GameEngine::Components::SkyEnvironment>>()
        .Each([&state, &found](GameEngine::ECS::EntityHandle,
                               const GameEngine::Components::SkyEnvironment& sky)
              {
                  if (found)
                      return;
                  state.hours = sky.TimeOfDayHours;
                  state.dayKeyTimesHours = sky.DayKeyTimesHours;
                  found = true; });
    return state;
}

} // namespace

PostProcessExtractContext MakePostProcessExtractContext(ECS::World& world, RenderServices* services)
{
    const WorldTimeOfDayState worldTimeOfDay = FindWorldTimeOfDayState(world);
    PostProcessExtractContext context{};
    context.Services = services;
    context.TimeOfDayHours = worldTimeOfDay.hours;
    context.DayKeyTimesHours = worldTimeOfDay.dayKeyTimesHours;
    const auto* sky = services ? services->GetFeature<SkyRenderFeature>() : nullptr;
    if (sky && sky->HasActiveSettings())
    {
        context.SunState = sky->GetSunState();
        const Rendering::SkySettings& published = sky->GetSettings();
        // Match the sky dome's day-key hour for this world (followed light, preview, or planet-local).
        if (published.groundWorldId == world.GetWorldId())
            context.TimeOfDayHours = published.dayKeyHours;
    }
    return context;
}

} // namespace Renderer
} // namespace Engine
} // namespace GameEngine
