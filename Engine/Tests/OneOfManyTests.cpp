// Several entities can speak for the whole world: two cameras, two skies, two seas. Each case adds two of one kind in
// both orders of the storage and expects the one that the Hierarchy lists first.
#include "Assets/HlodBakeDriver.h"
#include "Assets/HlodClustering.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/OneOfMany.h"
#include "Components/Rendering/AmbientLight.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/DDGIVolume.h"
#include "Components/Rendering/HLODVolume.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunIlluminance.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/AmbientLightSystem.h"
#include "ECSModules/Rendering/Systems/DDGIVolumeSystem.h"
#include "Engine/Rendering/Camera.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/PostProcessVolumeExtract.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Memory/AllocationCountScope.h"
#include "Ocean/OceanSeaLevel.h"
#include "SkySunAnchorHarness.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <string>

namespace GameEngine
{
namespace
{

struct Pair
{
    ECS::EntityHandle First;  // The Hierarchy lists it first.
    ECS::EntityHandle Second;
};

template <typename T>
ECS::EntityHandle AddAt(ECS::World& world, std::int32_t place, const T& component)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::HierarchyOrder{place});
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    world.AddComponentImmediate(entity, component);
    return entity;
}

template <typename T>
ECS::EntityHandle FirstInStorage(ECS::World& world)
{
    ECS::EntityHandle visited{};
    world.Query<ECS::Read<T>>().Each(
        [&visited](ECS::EntityHandle entity, const T&)
        {
            if (!visited.IsValid())
                visited = entity;
        });
    return visited;
}

// With `secondIsStoredFirst`, a query visits the second entity before the first one, and the second has the lower
// handle.
template <typename T>
Pair AddTwo(ECS::World& world, const T& first, const T& second, bool secondIsStoredFirst)
{
    constexpr std::int32_t kSecondPlace = 10;
    Pair pair;
    if (secondIsStoredFirst)
        pair.Second = AddAt(world, kSecondPlace, second);
    pair.First = world.CreateEntity();
    world.AddComponentImmediate(pair.First, Components::MakeName("Listed first"));
    world.AddComponentImmediate(pair.First, Components::HierarchyOrder{0});
    world.AddComponentImmediate(pair.First, Components::WorldTransform{});
    world.AddComponentImmediate(pair.First, first);
    if (!secondIsStoredFirst)
        pair.Second = AddAt(world, kSecondPlace, second);
    EXPECT_EQ(FirstInStorage<T>(world), secondIsStoredFirst ? pair.Second : pair.First)
        << "the pair does not test the order of the storage";
    return pair;
}

constexpr bool kBothOrders[] = {false, true};

Components::Skybox SkyboxWithHdri()
{
    Components::Skybox box{};
    std::snprintf(box.HDRIAssetGuid, sizeof(box.HDRIAssetGuid), "%s", "0123456789abcdef0123456789abcdef");
    return box;
}

Components::SkyEnvironment SkyAt(float hours)
{
    Components::SkyEnvironment sky{};
    sky.TimeOfDayHours = hours;
    return sky;
}

} // namespace

TEST(OneOfMany, TheCameraThatDrawsIsTheFirstInTheHierarchy)
{
    for (const bool secondIsStoredFirst : kBothOrders)
    {
        SCOPED_TRACE(secondIsStoredFirst);
        ECS::World world;
        Components::Camera first{};
        first.FovY = 40.0f;
        const Pair cameras = AddTwo(world, first, Components::Camera{}, secondIsStoredFirst);

        const auto active = Engine::Renderer::FindActiveCamera(world);
        ASSERT_TRUE(active.has_value());
        EXPECT_EQ(active->entity, cameras.First);
        EXPECT_FLOAT_EQ(active->params.FovY, 40.0f);
    }
}

// An entity that a script makes has no HierarchyOrder. The scene's camera draws on, also when it is listed far down.
TEST(OneOfMany, ACameraThatAScriptMakesDoesNotTakeThePicture)
{
    ECS::World world;
    const ECS::EntityHandle ofTheScene = AddAt(world, 5000, Components::Camera{});
    const ECS::EntityHandle made = world.CreateEntity();
    world.AddComponentImmediate(made, Components::Camera{});
    EXPECT_EQ(Engine::Renderer::FindActiveCamera(world)->entity, ofTheScene);

    world.DestroyEntityImmediate(ofTheScene);
    EXPECT_EQ(Engine::Renderer::FindActiveCamera(world)->entity, made);
}

// A component that somebody adds to the camera moves it to another place of the storage.
TEST(OneOfMany, AComponentThatIsAddedToTheCameraDoesNotChangeWhichOneDraws)
{
    ECS::World world;
    const ECS::EntityHandle first = AddAt(world, 0, Components::Camera{});
    AddAt(world, 10, Components::Camera{});
    world.AddComponentImmediate(first, Components::MakeName("Main Camera"));
    ASSERT_NE(FirstInStorage<Components::Camera>(world), first) << "the name did not move the camera in the storage";

    EXPECT_EQ(Engine::Renderer::FindActiveCamera(world)->entity, first);
}

TEST(OneOfMany, TheNextCameraDrawsWhenTheFirstIsSwitchedOffOrDestroyed)
{
    ECS::World world;
    const Pair cameras = AddTwo(world, Components::Camera{}, Components::Camera{}, false);
    const ECS::ComponentTypeId cameraType = ECS::GetComponentTypeId<Components::Camera>();

    ASSERT_TRUE(world.SetComponentEnabledImmediate(cameras.First, cameraType, false));
    EXPECT_EQ(Engine::Renderer::FindActiveCamera(world)->entity, cameras.Second);
    ASSERT_TRUE(world.SetComponentEnabledImmediate(cameras.First, cameraType, true));
    EXPECT_EQ(Engine::Renderer::FindActiveCamera(world)->entity, cameras.First);

    ASSERT_TRUE(world.SetEntityEnabledImmediate(cameras.First, false));
    EXPECT_EQ(Engine::Renderer::FindActiveCamera(world)->entity, cameras.Second);

    world.DestroyEntityImmediate(cameras.Second);
    EXPECT_FALSE(Engine::Renderer::FindActiveCamera(world).has_value());
}

TEST(OneOfMany, TheCameraIsFoundWithNoAllocation)
{
    ECS::World world;
    AddTwo(world, Components::Camera{}, Components::Camera{}, true);
    ASSERT_TRUE(Engine::Renderer::FindActiveCamera(world).has_value());

    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    const bool found = Engine::Renderer::FindActiveCamera(world).has_value();
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_TRUE(found);
}

TEST(OneOfMany, TheSkyIsTheFirstInTheHierarchyForTheLightTheFogAndThePicture)
{
    for (const bool secondIsStoredFirst : kBothOrders)
    {
        SCOPED_TRACE(secondIsStoredFirst);
        SkySunAnchorHarness harness;
        const Pair skies = AddTwo(harness.World, SkyAt(9.0f), SkyAt(17.0f), secondIsStoredFirst);

        EXPECT_EQ(Components::SkySunIlluminance::RenderedSky(harness.World), skies.First);
        EXPECT_FLOAT_EQ(Engine::Renderer::MakePostProcessExtractContext(harness.World, nullptr).TimeOfDayHours, 9.0f);

        harness.System.Update(harness.World, 0.0f);
        const auto* feature = harness.Services.GetFeature<Engine::Renderer::SkyRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_TRUE(feature->HasActiveSettings());
        EXPECT_FLOAT_EQ(feature->GetSettings().timeOfDayHours, 9.0f);
    }
}

// A skybox with no picture is no candidate, also when the Hierarchy lists it first.
TEST(OneOfMany, TheSkyboxIsTheFirstInTheHierarchyThatHasAPicture)
{
    for (const bool secondIsStoredFirst : kBothOrders)
    {
        SCOPED_TRACE(secondIsStoredFirst);
        ECS::World world;
        const Pair boxes = AddTwo(world, SkyboxWithHdri(), SkyboxWithHdri(), secondIsStoredFirst);
        AddAt(world, -10, Components::Skybox{});

        const Components::OneOfMany rendered = Components::SkySunIlluminance::RenderedSkybox(world);
        EXPECT_EQ(rendered.Entity(), boxes.First);
        EXPECT_EQ(rendered.Count(), 2u);
    }
}

// The author reads which one is used and what to do. An entity with no name is named by its handle.
TEST(OneOfMany, TheWarningNamesTheOneThatIsUsedAndTheFix)
{
    ECS::World world;
    const Pair skies = AddTwo(world, Components::SkyEnvironment{}, Components::SkyEnvironment{}, false);
    world.AddComponentImmediate(skies.First, Components::MakeName("Evening"));
    const auto text = [&world]
    {
        return Components::OneOfManyWarning(world, Components::FindOneOfMany<Components::SkyEnvironment>(world),
                                            "Sky Environment components are on");
    };
    EXPECT_EQ(text(), "2 Sky Environment components are on. 'Evening' is used, because it stands first in the scene "
                      "(Hierarchy, Sort By: Custom). Switch the others off, or drag the one that you want above it.");
    world.AddComponentImmediate(skies.First, Components::MakeName(""));
    EXPECT_NE(text().find("entity " + skies.First.ToString() + " is used"), std::string::npos) << text();
}

// Of two equal suns the sky takes the one with the lower handle, as the shadows do (FinalizeWorldLights).
TEST(OneOfMany, OfTwoEqualSunsTheSkyTakesTheLowerHandle)
{
    ECS::World world;
    Components::Light sun{};
    sun.Type = Components::LightType::Directional;
    const ECS::EntityHandle lower = AddAt(world, 10, sun);
    AddAt(world, 0, sun);
    world.AddComponentImmediate(lower, Components::MakeName("Sun"));
    ASSERT_NE(FirstInStorage<Components::Light>(world), lower);

    EXPECT_EQ(Components::SkySunIlluminance::ResolvedSunLight(world, Components::SkyEnvironment{}), lower);
}

TEST(OneOfMany, TheAmbientLightIsTheFirstInTheHierarchy)
{
    for (const bool secondIsStoredFirst : kBothOrders)
    {
        SCOPED_TRACE(secondIsStoredFirst);
        ECS::World world;
        Components::AmbientLight flat{};
        flat.Mode = Components::AmbientLightMode::Flat;
        Components::AmbientLight gradient{};
        gradient.Mode = Components::AmbientLightMode::Gradient;
        AddTwo(world, flat, gradient, secondIsStoredFirst);

        constexpr uint32 kFlatFloor = 1u;
        EXPECT_EQ(Engine::Renderer::AmbientLightSystem::ResolveActiveFloor(world).Mode, kFlatFloor);
    }
}

TEST(OneOfMany, TheDdgiVolumeIsTheFirstInTheHierarchy)
{
    for (const bool secondIsStoredFirst : kBothOrders)
    {
        SCOPED_TRACE(secondIsStoredFirst);
        ECS::World world;
        Components::DDGIVolume first{};
        first.Intensity = 3.0f;
        AddTwo(world, first, Components::DDGIVolume{}, secondIsStoredFirst);

        EXPECT_FLOAT_EQ(Engine::Renderer::DDGIVolumeSystem::ResolveActiveVolume(world).Intensity, 3.0f);
    }
}

TEST(OneOfMany, TheHlodBakeReadsTheFirstVolumeInTheHierarchy)
{
    for (const bool secondIsStoredFirst : kBothOrders)
    {
        SCOPED_TRACE(secondIsStoredFirst);
        ECS::World world;
        Components::HLODVolume first{};
        first.CellSize = 321.0f;
        AddTwo(world, first, Components::HLODVolume{}, secondIsStoredFirst);

        Hlod::GridConfig config;
        ASSERT_TRUE(Hlod::ResolveHlodVolumeConfig(world, config));
        EXPECT_FLOAT_EQ(config.CellSize, 321.0f);
    }
}

TEST(OneOfMany, TheSeaIsTheFirstInTheHierarchy)
{
    for (const bool secondIsStoredFirst : kBothOrders)
    {
        SCOPED_TRACE(secondIsStoredFirst);
        ECS::World world;
        const Pair seas = AddTwo(world, Components::OceanSurface{}, Components::OceanSurface{}, secondIsStoredFirst);
        EXPECT_EQ(Ocean::FindSea(world), seas.First);
    }
}

} // namespace GameEngine
