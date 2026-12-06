// A SceneWind with its layers saves into a scene file and loads back with every value.

#include "Components/SceneWind.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>

using namespace GameEngine;

TEST(SceneWindScene, ASceneWindWithLayersRoundTripsThroughASceneFile)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("GameEngine_SceneWind_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    const std::filesystem::path path = directory / "Wind.scene";

    Components::SceneWind wind;
    wind.BlowsToward = -143.5f;
    wind.Speed = 18.25f;
    wind.Gustiness = 0.6f;
    wind.GustSize = 20.0f;
    wind.GustSeed = 7.0f;
    wind.LayerCount = 2;
    wind.Layers[0] = {500.0f, 60.0f, 14.0f};
    wind.Layers[1] = {2000.0f, 75.5f, 0.0f};
    ECS::World original;
    original.AddComponentImmediate(original.CreateEntity(), wind);
    ASSERT_TRUE(Scene::WriteSceneFile(original, path));

    ECS::World loaded;
    ASSERT_TRUE(Scene::ReadSceneInto(loaded, path, Scene::SceneReadOptions{}));
    int found = 0;
    loaded.Query<ECS::Read<Components::SceneWind>>().Each(
        [&found, &wind](const Components::SceneWind& read)
        {
            ++found;
            EXPECT_EQ(read.BlowsToward, wind.BlowsToward);
            EXPECT_EQ(read.Speed, wind.Speed);
            EXPECT_EQ(read.Gustiness, wind.Gustiness);
            EXPECT_EQ(read.GustSize, wind.GustSize);
            EXPECT_EQ(read.GustSeed, wind.GustSeed);
            EXPECT_EQ(read.LayerCount, wind.LayerCount);
            for (uint32 index = 0; index < Components::kMaxSceneWindLayers; ++index)
            {
                EXPECT_EQ(read.Layers[index].Height, wind.Layers[index].Height) << "layer " << index;
                EXPECT_EQ(read.Layers[index].BlowsToward, wind.Layers[index].BlowsToward) << "layer " << index;
                EXPECT_EQ(read.Layers[index].Speed, wind.Layers[index].Speed) << "layer " << index;
            }
        });
    EXPECT_EQ(found, 1);

    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
}
