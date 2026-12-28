// The per-view light uniform buffer carries the wind clock that both the depth
// prepass and the colour vertex stage deform by (instance_io.glsl reads
// Light.uTimeParams.zw), and it is one slot of a per-frame ring. It therefore
// has exactly one writer, WriteViewLightBuffer, which runs inside an acquired
// frame. A second writer in the application update phase changed those bytes
// while a frame still in flight was reading them: the canopy collapsed for a
// frame, or one mesh drew at two wind offsets at once.
//
// BeginWorldDrawFrame is that update-phase caller. This pins that it leaves the
// buffer alone. The ring rotates at IDevice::GetFrameRingDepth(), the depth of
// every per-frame ring, so a set that binds it repeats with the other rings.

#include <gtest/gtest.h>

#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Ocean/Systems/OceanExtractionSystem.h"
#include "Rendering/Core/Device.h"
#include "TestDeviceHelper.h"
#include "WindECS/Systems/SceneWindSystem.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <numbers>
#include <utility>
#include <vector>

using namespace GameEngine;
using GameEngine::Engine::Renderer::ForwardLightUBO;
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::ViewWaterLight;
using GameEngine::Engine::Renderer::WaterLight;

namespace
{
// A value no clock ever produces, so a surviving copy proves nobody wrote.
constexpr float kClockSentinel = -12345.0f;

// uWind.xy of the light buffer that the view's last WriteViewLightBuffer filled: m/s along world X and Z.
Mathematics::Vector2 ReadViewWind(Rendering::IDevice& device, const RenderServices& rs, Rendering::ViewId view)
{
    const Rendering::BufferHandle lightBuffer = rs.Views().FindPerView(view)->CurrentLightBuffer();
    float readBack[4] = {};
    const void* mapped = device.MapBuffer(lightBuffer);
    EXPECT_NE(mapped, nullptr);
    if (mapped)
        std::memcpy(readBack, static_cast<const char*>(mapped) + offsetof(ForwardLightUBO, uWind), sizeof(readBack));
    device.UnmapBuffer(lightBuffer);
    return {readBack[0], readBack[1]};
}

// The light buffer that the view's last WriteViewLightBuffer filled.
ForwardLightUBO ReadViewLight(Rendering::IDevice& device, const RenderServices& rs, Rendering::ViewId view)
{
    ForwardLightUBO light{};
    const Rendering::BufferHandle lightBuffer = rs.Views().FindPerView(view)->CurrentLightBuffer();
    const void* mapped = device.MapBuffer(lightBuffer);
    EXPECT_NE(mapped, nullptr);
    if (mapped)
        std::memcpy(static_cast<void*>(&light), mapped, sizeof(light));
    device.UnmapBuffer(lightBuffer);
    return light;
}

void ExpectVector(const Mathematics::Vector4& actual, const Mathematics::Vector3& expected, float w)
{
    EXPECT_EQ(actual.x, expected.x);
    EXPECT_EQ(actual.y, expected.y);
    EXPECT_EQ(actual.z, expected.z);
    EXPECT_EQ(actual.w, w);
}

void ExpectWater(const ForwardLightUBO& light, const WaterLight& water)
{
    ExpectVector(light.uWaterLight, water.AttenuationPerMeter, water.SurfaceY);
    for (size_t box = 0; box < water.DryBoxes.size(); ++box)
    {
        SCOPED_TRACE(::testing::Message() << "dry box " << box);
        ExpectVector(light.uWaterDryMin[box], water.DryBoxes[box].Min, 0.0f);
        ExpectVector(light.uWaterDryMax[box], water.DryBoxes[box].Max, 0.0f);
    }
}
} // namespace

TEST(ViewLightBufferWriter, BeginWorldDrawFrameDoesNotTouchThePerViewLightBuffer)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    const Rendering::ViewId viewId =
        rs.Views().AllocateView("LightBufferWriterTestView", Rendering::CameraId{});

    ASSERT_TRUE(device->BeginFrame());
    rs.WriteViewLightBuffer(viewId);

    const auto* perView = rs.Views().FindPerView(viewId);
    ASSERT_NE(perView, nullptr);
    const Rendering::BufferHandle lightBuffer = perView->CurrentLightBuffer();
    ASSERT_TRUE(lightBuffer.IsValid()) << "setup: the writer must have allocated this slot";

    const float sentinel[4] = {kClockSentinel, kClockSentinel, kClockSentinel, kClockSentinel};
    device->UpdateBuffer(lightBuffer, offsetof(ForwardLightUBO, uTimeParams), sizeof(sentinel),
                         sentinel);

    rs.BeginWorldDrawFrame();

    float readBack[4] = {};
    void* mapped = device->MapBuffer(lightBuffer);
    ASSERT_NE(mapped, nullptr);
    std::memcpy(readBack,
                static_cast<const char*>(mapped) + offsetof(ForwardLightUBO, uTimeParams),
                sizeof(readBack));
    device->UnmapBuffer(lightBuffer);

    for (int lane = 0; lane < 4; ++lane)
        EXPECT_FLOAT_EQ(readBack[lane], kClockSentinel)
            << "lane " << lane
            << " changed: BeginWorldDrawFrame wrote the per-view light buffer, which it reaches "
               "from the application update phase, before the frame that last bound this slot is "
               "fenced";

    rs.Shutdown();
    device->Shutdown();
}

TEST(ViewLightBufferWriter, TheCurrentLightBufferRepeatsAtTheFrameRingDepth)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    const Rendering::ViewId viewId =
        rs.Views().AllocateView("LightBufferRingTestView", Rendering::CameraId{});

    const uint32_t depth = device->GetFrameRingDepth();
    std::vector<Rendering::BufferHandle> bound;
    for (uint32_t frame = 0; frame < 2u * depth; ++frame)
    {
        ASSERT_TRUE(device->BeginFrame());
        rs.WriteViewLightBuffer(viewId);
        const auto* perView = rs.Views().FindPerView(viewId);
        ASSERT_NE(perView, nullptr);
        bound.push_back(perView->CurrentLightBuffer());
        ASSERT_TRUE(bound.back().IsValid()) << "frame " << frame;
        device->Present();
    }

    for (uint32_t frame = 1; frame < 2u * depth; ++frame)
        EXPECT_NE(bound[frame], bound[frame - 1])
            << "frame " << frame << " binds the light buffer of the frame before, which the GPU may still read";
    for (uint32_t frame = depth; frame < 2u * depth; ++frame)
        EXPECT_EQ(bound[frame], bound[frame - depth])
            << "frame " << frame << " binds another light buffer than frame " << frame - depth
            << ": the ring does not rotate at the frame ring depth, so the per-pass sets that bind it never repeat";

    rs.Shutdown();
    device->Shutdown();
}

// The light buffer carries the world's steady scene wind (uWind.xy, m/s along world X and Z): the water's ripples
// travel with it. A view of a world whose extraction submitted a wind reads it; a view of a world with none reads calm
// air. After the ring's first round a frame allocates nothing for it.
TEST(ViewLightBufferWriter, TheLightBufferCarriesItsWorldsSceneWind)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    constexpr uint64 kWindyWorld = 7;
    constexpr uint64 kCalmWorld = 8;
    const Mathematics::Vector2 wind{-1.5f, 4.0f};
    const Rendering::ViewId windy = rs.Views().AllocateView("LightBufferWindyView", Rendering::CameraId{});
    rs.Views().SetViewWorldId(windy, kWindyWorld);
    const Rendering::ViewId calm = rs.Views().AllocateView("LightBufferCalmView", Rendering::CameraId{});
    rs.Views().SetViewWorldId(calm, kCalmWorld);

    const uint32_t depth = device->GetFrameRingDepth();
    for (uint32_t frame = 0; frame <= depth; ++frame)
    {
        ASSERT_TRUE(device->BeginFrame());
        rs.BeginWorldDrawFrame();
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        rs.SetWorldWind(kWindyWorld, wind);
        rs.WriteViewLightBuffer(windy);
        rs.WriteViewLightBuffer(calm);
        if (frame == depth)
            EXPECT_EQ(allocations.Count(), 0u) << "a warm frame allocates for the scene wind";

        for (const auto& [view, expected] : {std::pair{windy, wind}, std::pair{calm, Mathematics::Vector2{}}})
        {
            const Mathematics::Vector2 readBack = ReadViewWind(*device, rs, view);
            EXPECT_EQ(readBack.x, expected.x) << "frame " << frame;
            EXPECT_EQ(readBack.y, expected.y) << "frame " << frame;
        }
        device->Present();
    }

    rs.Shutdown();
    device->Shutdown();
}

// The extraction sends each world's steady scene wind into the light buffers of its views. A global Wind Volume of
// 8 m/s toward 30 degrees reads (6.93, 4.0) along world X and Z; a world with no Wind Volume reads calm air.
TEST(ViewLightBufferWriter, TheExtractionSendsEachWorldsSceneWindToItsViews)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    {
        ECS::World windy;
        ECS::World calm;
        constexpr float kBlowsToward = 30.0f * std::numbers::pi_v<float> / 180.0f;
        Components::WindVolume volume{};
        volume.IsGlobal = true;
        volume.DirectionX = std::cos(kBlowsToward);
        volume.DirectionZ = std::sin(kBlowsToward);
        volume.Speed = 8.0f;
        windy.AddComponentImmediate(windy.CreateEntity(), volume);

        const Rendering::ViewId windyView = rs.Views().AllocateView("ExtractionWindyView", Rendering::CameraId{});
        rs.Views().SetViewWorldId(windyView, windy.GetWorldId());
        const Rendering::ViewId calmView = rs.Views().AllocateView("ExtractionCalmView", Rendering::CameraId{});
        rs.Views().SetViewWorldId(calmView, calm.GetWorldId());

        WindECS::SceneWindSystem windyWind;
        WindECS::SceneWindSystem calmWind;
        Engine::Renderer::RenderExtractionSystem windyExtraction(&rs);
        Engine::Renderer::RenderExtractionSystem calmExtraction(&rs);
        ASSERT_TRUE(device->BeginFrame());
        rs.BeginWorldDrawFrame();
        windyWind.Update(windy, 1.0f / 60.0f);
        calmWind.Update(calm, 1.0f / 60.0f);
        windyExtraction.Update(windy, 1.0f / 60.0f);
        calmExtraction.Update(calm, 1.0f / 60.0f);
        rs.WriteViewLightBuffer(windyView);
        rs.WriteViewLightBuffer(calmView);

        const Mathematics::Vector2 windyRead = ReadViewWind(*device, rs, windyView);
        EXPECT_NEAR(windyRead.x, 8.0f * std::cos(kBlowsToward), 1e-4f);
        EXPECT_NEAR(windyRead.y, 4.0f, 1e-4f);
        const Mathematics::Vector2 calmRead = ReadViewWind(*device, rs, calmView);
        EXPECT_EQ(calmRead.x, 0.0f);
        EXPECT_EQ(calmRead.y, 0.0f);
        device->Present();
    }

    rs.Shutdown();
    device->Shutdown();
}

// The light buffer carries the water that takes a share of its world's light; a view of a world with none reads zeros,
// which take nothing. After the ring's first round a frame allocates nothing for it.
TEST(ViewLightBufferWriter, TheLightBufferCarriesItsWorldsWaterLight)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    constexpr uint64 kSeaWorld = 7;
    constexpr uint64 kDryWorld = 8;
    WaterLight sea{};
    sea.AttenuationPerMeter = Mathematics::Vector3(0.3f, 0.05f, 0.03f);
    sea.SurfaceY = -15.0f;
    sea.DryBoxes[3] = {Mathematics::Vector3(-4.0f, -30.0f, 2.0f), Mathematics::Vector3(6.0f, -20.0f, 9.0f)};
    const Rendering::ViewId wet = rs.Views().AllocateView("LightBufferSeaView", Rendering::CameraId{});
    rs.Views().SetViewWorldId(wet, kSeaWorld);
    const Rendering::ViewId dry = rs.Views().AllocateView("LightBufferDryView", Rendering::CameraId{});
    rs.Views().SetViewWorldId(dry, kDryWorld);

    const uint32_t depth = device->GetFrameRingDepth();
    for (uint32_t frame = 0; frame <= depth; ++frame)
    {
        ASSERT_TRUE(device->BeginFrame());
        rs.BeginWorldDrawFrame();
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        rs.SetWorldWaterLight(kSeaWorld, sea);
        rs.WriteViewLightBuffer(wet);
        rs.WriteViewLightBuffer(dry);
        if (frame == depth)
            EXPECT_EQ(allocations.Count(), 0u) << "a warm frame allocates for the water";
        ExpectWater(ReadViewLight(*device, rs, wet), sea);
        ExpectWater(ReadViewLight(*device, rs, dry), WaterLight{});
        // A capture that a surface reads later holds light that no water has filtered.
        rs.WriteViewLightBuffer(wet, ViewWaterLight::Unfiltered);
        ExpectWater(ReadViewLight(*device, rs, wet), WaterLight{});
        device->Present();
    }

    rs.Shutdown();
    device->Shutdown();
}

// The ocean's extraction sends the sea's attenuation, its rest level and its dry boxes to the views of its world. A sea
// with the default attenuation sends nothing: every scene that does not set it keeps its light.
TEST(ViewLightBufferWriter, TheOceansExtractionSendsTheWaterOfTheSea)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    for (const bool filters : {true, false})
    {
        SCOPED_TRACE(filters ? "a sea that filters" : "a sea of the defaults");
        ECS::World world;
        Components::OceanSurface surface{};
        if (filters)
            surface.UnderwaterLightAttenuation = {0.3f, 0.05f, -1.0f, 1.0f};
        Components::WorldTransform seaPlace{};
        seaPlace.Position = Mathematics::WorldPosition{0.0, -15.0, 0.0};
        const ECS::EntityHandle sea = world.CreateEntity();
        world.AddComponentImmediate(sea, surface);
        world.AddComponentImmediate(sea, seaPlace);
        Components::OceanUnderwaterExclusionVolume room{};
        room.ExtentX = 5.0f;
        room.ExtentY = 2.0f;
        room.ExtentZ = 3.0f;
        Components::WorldTransform roomPlace{};
        roomPlace.Position = Mathematics::WorldPosition{1500.0, -28.0, -700.0};
        const ECS::EntityHandle dry = world.CreateEntity();
        world.AddComponentImmediate(dry, room);
        world.AddComponentImmediate(dry, roomPlace);

        const Rendering::ViewId view = rs.Views().AllocateView("ExtractionSeaView", Rendering::CameraId{});
        rs.Views().SetViewWorldId(view, world.GetWorldId());
        Ocean::OceanExtractionSystem extraction(&rs);
        ASSERT_TRUE(device->BeginFrame());
        rs.BeginWorldDrawFrame();
        extraction.Update(world, 1.0f / 60.0f);
        rs.WriteViewLightBuffer(view);

        WaterLight expected{};
        if (filters)
        {
            // A negative attenuation would add light on the way down: it counts as none.
            expected.AttenuationPerMeter = Mathematics::Vector3(0.3f, 0.05f, 0.0f);
            expected.SurfaceY = -15.0f;
            expected.DryBoxes[0] = {Mathematics::Vector3(1495.0f, -30.0f, -703.0f),
                                    Mathematics::Vector3(1505.0f, -26.0f, -697.0f)};
        }
        ExpectWater(ReadViewLight(*device, rs, view), expected);
        device->Present();
    }

    rs.Shutdown();
    device->Shutdown();
}

// The light buffer holds one level of water for a whole world. A sea that a water body confines, or that stands beside a
// bounded underwater volume, is not everywhere under its level, so it sends no water: dry ground under that level keeps
// its light.
TEST(ViewLightBufferWriter, ASeaThatIsNotEverywhereUnderItsLevelSendsNoWater)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    enum class Bounds
    {
        Open,
        ConfinedByABody,
        BesideAVolume
    };
    for (const Bounds bounds : {Bounds::Open, Bounds::ConfinedByABody, Bounds::BesideAVolume})
    {
        SCOPED_TRACE(::testing::Message() << "bounds " << static_cast<int>(bounds));
        ECS::World world;
        Components::OceanSurface surface{};
        surface.UnderwaterLightAttenuation = {0.3f, 0.05f, 0.03f, 1.0f};
        const ECS::EntityHandle sea = world.CreateEntity();
        world.AddComponentImmediate(sea, surface);
        world.AddComponentImmediate(sea, Components::WorldTransform{});
        const ECS::EntityHandle bounded = world.CreateEntity();
        world.AddComponentImmediate(bounded, Components::WorldTransform{});
        if (bounds == Bounds::ConfinedByABody)
        {
            Components::OceanWaterBody body{};
            body.ConfineSurface = true;
            body.UnderwaterVolume = false;
            world.AddComponentImmediate(bounded, body);
        }
        else if (bounds == Bounds::BesideAVolume)
            world.AddComponentImmediate(bounded, Components::OceanUnderwaterVolume{});

        const Rendering::ViewId view = rs.Views().AllocateView("BoundedSeaView", Rendering::CameraId{});
        rs.Views().SetViewWorldId(view, world.GetWorldId());
        Ocean::OceanExtractionSystem extraction(&rs);
        ASSERT_TRUE(device->BeginFrame());
        rs.BeginWorldDrawFrame();
        extraction.Update(world, 1.0f / 60.0f);
        rs.WriteViewLightBuffer(view);
        EXPECT_EQ(ReadViewLight(*device, rs, view).uWaterLight.x, bounds == Bounds::Open ? 0.3f : 0.0f);
        device->Present();
    }

    rs.Shutdown();
    device->Shutdown();
}
