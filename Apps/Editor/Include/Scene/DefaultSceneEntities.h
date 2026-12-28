#pragma once

#include "Components/Rendering/PostProcessEffects/BloomEffect.h"
#include "Components/Rendering/PostProcessEffects/ColorGradeEffect.h"
#include "Components/Rendering/PostProcessEffects/VolumetricClouds.h"
#include "Components/Rendering/PostProcessEffects/VolumetricCloudsPresets.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Types/Types.h"

namespace GameEngine
{
namespace ECS { class World; }
namespace Engine::Renderer { class RenderServices; }

namespace Editor
{

// The global Wind Volume in a new scene. At 8 m/s the pattern travels at 18 m/s.
inline constexpr float32 kSceneWindAngleRadians = -2.5f;
inline constexpr float32 kSceneGustSizeMeters = 20.0f;
inline constexpr float32 kSceneGustFrequency = 1.125f;
inline constexpr float32 kSceneGustSeed = 3.0f;

// The light of a new scene: the sky, without its Sun Light link, and the clouds, the color grade, and the bloom on the
// global volume. The project templates write the same values in their scene files; ShippedTemplateSceneTests compares.

inline Components::SkyEnvironment MakeNewSceneSky()
{
    Components::SkyEnvironment sky{};
    // A low sun in the west-southwest, over the default camera's left shoulder: warm fronts and long shadows.
    sky.TimeOfDayHours = 16.5f;
    // More light from the sky, so a side in the shade still shows its shape.
    sky.IblIntensity = 1.3f;
    return sky;
}

inline Components::VolumetricClouds MakeNewSceneClouds()
{
    Components::VolumetricClouds clouds{};
    // Small, separate cumulus down toward the horizon, so the sky shows scale and depth.
    Components::ApplyVolumetricCloudsPreset(clouds, Components::VolumetricCloudsPreset::CumulusField);
    return clouds;
}

inline Components::ColorGradeEffect MakeNewSceneGrade()
{
    Components::ColorGradeEffect grade{};
    // A little more depth between light and shade. This value and the next one turn on the full-screen grade pass.
    grade.Contrast = 1.05f;
    // A little more blue in the sky and warmth in the sunlight.
    grade.Saturation = 1.1f;
    return grade;
}

inline Components::BloomEffect MakeNewSceneBloom()
{
    Components::BloomEffect bloom{};
    // The full glow is for what is brighter than the display's white.
    bloom.Threshold = 1.25f;
    // A soft start, so no line shows where the glow begins.
    bloom.Knee = 0.6f;
    // A faint glow, so sunlit clouds keep their edges.
    bloom.Intensity = 0.22f;
    return bloom;
}

// Seeds a freshly-cleared world with a basic set of entities so the scene
// view is immediately usable: directional light, sky environment, Wind Volume, main camera,
// global post-process volume with the default height fog, clouds, a light color grade, and a faint bloom, ground
// plane, and two spheres (one with the mirror material that shows the environment it
// reflects). It seeds no reflection probe: a new scene's ambient and
// reflections come from the sky.
void SeedDefaultSceneEntities(ECS::World& world, Engine::Renderer::RenderServices* renderServices);

} // namespace Editor
} // namespace GameEngine
