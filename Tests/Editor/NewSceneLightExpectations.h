#pragma once

#include "Components/Rendering/PostProcessEffects/AmbientOcclusionEffect.h"
#include "Components/Rendering/PostProcessEffects/BloomEffect.h"
#include "Components/Rendering/PostProcessEffects/ColorGradeEffect.h"
#include "Components/Rendering/PostProcessEffects/VolumetricClouds.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "RegisteredFields.h"
#include "Scene/DefaultSceneEntities.h"

#include <gtest/gtest.h>

namespace GameEngine::GlobalVolumeTests
{

using RegisteredFieldTests::ExpectEveryRegisteredFieldAtDefault;
using RegisteredFieldTests::ExpectEveryRegisteredFieldEquals;

// Expects one global volume that carries ambient occlusion with every registered field at the component default.
inline void ExpectTheGlobalVolumeHasDefaultOcclusion(ECS::World& world)
{
    int volumes = 0;
    world.Query<ECS::Read<Components::PostProcessVolume>>().Each(
        [&](ECS::EntityHandle entity, const Components::PostProcessVolume& volume)
        {
            ++volumes;
            EXPECT_TRUE(volume.IsGlobal);
            const auto* occlusion = world.GetComponent<Components::AmbientOcclusionEffect>(entity);
            ASSERT_NE(occlusion, nullptr) << "the global volume carries ambient occlusion";
            ExpectEveryRegisteredFieldAtDefault(*occlusion);
        });
    EXPECT_EQ(volumes, 1);
}

// Expects the light of a new scene: one sky that holds MakeNewSceneSky's values and links a sun, and one global volume
// with MakeNewSceneClouds, MakeNewSceneGrade, and MakeNewSceneBloom.
inline void ExpectTheLightOfANewScene(ECS::World& world)
{
    int skies = 0;
    world.Query<ECS::Read<Components::SkyEnvironment>>().Each(
        [&](ECS::EntityHandle, const Components::SkyEnvironment& sky)
        {
            ++skies;
            EXPECT_TRUE(world.IsValid(sky.SunLight)) << "the sky drives the scene's sun";
            Components::SkyEnvironment wanted = Editor::MakeNewSceneSky();
            wanted.SunLight = sky.SunLight;
            ExpectEveryRegisteredFieldEquals(sky, wanted);
        });
    EXPECT_EQ(skies, 1);

    int volumes = 0;
    world.Query<ECS::Read<Components::PostProcessVolume>>().Each(
        [&](ECS::EntityHandle entity, const Components::PostProcessVolume& volume)
        {
            ++volumes;
            EXPECT_TRUE(volume.IsGlobal);
            const auto* clouds = world.GetComponent<Components::VolumetricClouds>(entity);
            ASSERT_NE(clouds, nullptr) << "the global volume carries the clouds";
            ExpectEveryRegisteredFieldEquals(*clouds, Editor::MakeNewSceneClouds());
            const auto* grade = world.GetComponent<Components::ColorGradeEffect>(entity);
            ASSERT_NE(grade, nullptr) << "the global volume carries the color grade";
            ExpectEveryRegisteredFieldEquals(*grade, Editor::MakeNewSceneGrade());
            const auto* bloom = world.GetComponent<Components::BloomEffect>(entity);
            ASSERT_NE(bloom, nullptr) << "the global volume carries bloom";
            ExpectEveryRegisteredFieldEquals(*bloom, Editor::MakeNewSceneBloom());
        });
    EXPECT_EQ(volumes, 1);
}

} // namespace GameEngine::GlobalVolumeTests
