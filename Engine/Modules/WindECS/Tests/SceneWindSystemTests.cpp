// SceneWindSystem: the gather of the scene's Wind Volumes and planet into the frame's wind query, the check
// of out-of-range values against the one range of each value, and the gusts that move with the air and do
// not jump when the wind turns.

#include "Components/Name.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/SceneEntityTag.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Time.h"
#include "EngineLogCapture.h"
#include "Memory/AllocationCountScope.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/SystemScheduling.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "Engine/Rendering/WindField.h"
#include "WindECS/Systems/SceneWindSystem.h"

#include <gtest/gtest.h>

#include <cmath>
#include <format>
#include <limits>
#include <numbers>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

void ExpectVectorNear(const Mathematics::Vector3& actual, const Mathematics::Vector3& expected, float tolerance)
{
    EXPECT_NEAR(actual.x, expected.x, tolerance);
    EXPECT_NEAR(actual.y, expected.y, tolerance);
    EXPECT_NEAR(actual.z, expected.z, tolerance);
}

void ExpectTravelNear(const Mathematics::Vector3F64& actual, const Mathematics::Vector3F64& expected, double tolerance)
{
    EXPECT_NEAR(actual.X, expected.X, tolerance);
    EXPECT_NEAR(actual.Y, expected.Y, tolerance);
    EXPECT_NEAR(actual.Z, expected.Z, tolerance);
}

Components::WindVolume WindToward(float blowsToward, float speed)
{
    Components::WindVolume wind;
    wind.IsGlobal = true;
    wind.DirectionX = std::cos(blowsToward * std::numbers::pi_v<float> / 180.0f);
    wind.DirectionZ = std::sin(blowsToward * std::numbers::pi_v<float> / 180.0f);
    wind.Speed = speed;
    return wind;
}

// Stamps a frame of `seconds` and advances the clock of the world by it, as the frame loop does at a rate of 1.
void AdvanceWindClock(float seconds)
{
    Time::Detail::SetFrameDeltaTime(seconds);
    Time::Detail::AdvanceAnimationClock(1.0);
}

// The factor of the wind now over the steady wind at each of a row of ground points.
std::vector<float> GustFactors(const ECS::World& world)
{
    const auto query = Engine::Renderer::WindField::Read(world);
    std::vector<float> factors;
    for (int index = 0; index < 32; ++index)
    {
        const Mathematics::WorldPosition point{index * 13.0, 1.0, index * -7.0};
        factors.push_back(query.SampleNow(point).Length() / query.SampleMean(point).Velocity.Length());
    }
    return factors;
}

} // namespace

TEST(SceneWindSystem, ALocalDraftMovesOnlyTheAirInsideItUntilDisabled)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    const auto draft = world.CreateEntity();
    auto wind = WindToward(0.0f, 4.0f);
    wind.IsGlobal = false;
    world.AddComponentImmediate(draft, wind);
    world.AddComponentImmediate(draft, Components::WorldTransform{});
    system.Update(world, 0.0f);
    const auto local = Engine::Renderer::WindField::Read(world);
    EXPECT_FLOAT_EQ(local.SampleMean({}).Velocity.x, 4.0f);
    const Mathematics::WorldPosition outside{500.0, 0.0, 0.0};
    EXPECT_FLOAT_EQ(local.SampleMean(outside).Velocity.Length(), 0.0f);
    EXPECT_FLOAT_EQ(local.SampleNow(outside).Length(), 0.0f);

    ECS::Entity(&world, draft).SetEnabled<Components::WindVolume>(false);
    system.Update(world, 0.0f);
    const auto calm = Engine::Renderer::WindField::Read(world);
    EXPECT_FLOAT_EQ(calm.SampleMean({}).Velocity.Length(), 0.0f);
    EXPECT_FLOAT_EQ(calm.SampleMean({}).Gustiness, 0.0f);
    EXPECT_FLOAT_EQ(calm.SampleNow({}).Length(), 0.0f);
}

TEST(SceneWindSystem, TheLastOverrideInPriorityAndHandleOrderWins)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    const ECS::EntityHandle first = world.CreateEntity();
    const ECS::EntityHandle second = world.CreateEntity();
    world.AddComponentImmediate(second, WindToward(90.0f, 12.0f));
    world.AddComponentImmediate(first, WindToward(0.0f, 3.0f));
    system.Update(world, 0.0f);
    ExpectVectorNear(Engine::Renderer::WindField::Read(world).SampleMean({}).Velocity, {0.0f, 0.0f, 12.0f}, 1.0e-5f);
}

TEST(SceneWindSystem, SavedIdsKeepEqualPriorityOverridesInOrderAcrossDifferentLoadOrders)
{
    for (bool reverse : {false, true})
    {
        ECS::World world;
        WindECS::SceneWindSystem system;
        auto first = world.CreateEntity();
        auto last = world.CreateEntity();
        if (reverse)
            std::swap(first, last);
        world.AddComponentImmediate(first, Components::MakeSceneEntityTag("breeze"));
        world.AddComponentImmediate(last, Components::MakeSceneEntityTag("storm"));
        world.AddComponentImmediate(first, WindToward(0.0f, 3.0f));
        world.AddComponentImmediate(last, WindToward(90.0f, 12.0f));
        system.Update(world, 0.0f);
        ExpectVectorNear(Engine::Renderer::WindField::Read(world).SampleMean({}).Velocity, {0.0f, 0.0f, 12.0f}, 1.0e-5f);
    }
}

TEST(SceneWindSystem, EqualPrioritySheltersApplyAfterGlobalWindBeforeAndAfterSaving)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    const auto local = world.CreateEntity();
    const auto global = world.CreateEntity();
    auto shelter = WindToward(0.0f, 0.0f);
    shelter.IsGlobal = false;
    world.AddComponentImmediate(global, WindToward(0.0f, 8.0f));
    world.AddComponentImmediate(global, Components::MakeSceneEntityTag("wind"));
    world.AddComponentImmediate(local, Components::WorldTransform{});
    world.AddComponentImmediate(local, shelter);
    const auto check = [&]()
    {
        system.Update(world, 0.0f);
        const auto field = Engine::Renderer::WindField::Read(world);
        EXPECT_FLOAT_EQ(field.SampleMean({}).Velocity.Length(), 0.0f);
        EXPECT_FLOAT_EQ(field.SampleMean({10.0, 0.0, 0.0}).Velocity.x, 8.0f);
        EXPECT_FLOAT_EQ(field.SampleGlobalMean({}).Velocity.x, 8.0f);
        std::vector<Rendering::WindVolumeGPU> overlays;
        field.ExtractOverlays({}, overlays);
        EXPECT_EQ(overlays.size(), 1u);
    };
    check();
    world.AddComponentImmediate(local, Components::MakeSceneEntityTag("courtyard"));
    check();
    *world.GetComponentForWrite<Components::SceneEntityTag>(local) = Components::MakeSceneEntityTag("yard");
    check();
}

TEST(SceneWindSystem, CompetingGlobalOverridesWarnOncePerSetAndNameTheWinner)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    const auto add = [&](std::string_view id)
    {
        const auto entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Components::MakeSceneEntityTag(id));
        world.AddComponentImmediate(entity, WindToward(0.0f, 8.0f));
        return entity;
    };
    const auto first = add("breeze");
    const auto second = add("storm");
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    system.Update(world, 0.0f);
    world.GetComponentForWrite<Components::WindVolume>(first)->Speed = 5.0f;
    system.Update(world, 0.1f);
    world.GetComponentForWrite<Components::WindVolume>(second)->Priority = 1;
    system.Update(world, 0.1f);
    world.GetComponentForWrite<Components::WindVolume>(second)->Priority = 0;
    system.Update(world, 0.1f);
    Logger::Log::Flush();
    int count = 0;
    for (const auto& line : lines)
    {
        if (line.find("Wind Volume") == std::string::npos)
            continue;
        ++count;
        EXPECT_EQ(line.find("Saving"), std::string::npos);
        EXPECT_NE(line.find("storm applies"), std::string::npos);
        EXPECT_NE(line.find("breeze"), std::string::npos);
        EXPECT_NE(line.find("Priority"), std::string::npos);
    }
    EXPECT_EQ(count, 2);
}

TEST(SceneWindSystem, ARepeatedWindIdNamesBothEntitiesAndTheWinner)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    const auto a = world.CreateEntity();
    const auto b = world.CreateEntity();
    world.AddComponentImmediate(a, Components::MakeName("Harbor"));
    world.AddComponentImmediate(b, Components::MakeName("Cliff"));
    for (const auto entity : {a, b})
    {
        world.AddComponentImmediate(entity, Components::MakeSceneEntityTag("breeze"));
        world.AddComponentImmediate(entity, WindToward(0.0f, 8.0f));
    }
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    system.Update(world, 0.0f);
    Logger::Log::Flush();
    int count = 0;
    for (const auto& line : lines)
    {
        if (line.find("Wind Volume") == std::string::npos)
            continue;
        ++count;
        EXPECT_NE(line.find("Saving"), std::string::npos);
        EXPECT_NE(line.find("Harbor"), std::string::npos);
        EXPECT_NE(line.find("Cliff"), std::string::npos);
        EXPECT_NE(line.find(std::format("breeze (entity {})", a.Index)), std::string::npos);
        EXPECT_NE(line.find(std::format("breeze (entity {}) applies", b.Index)), std::string::npos);
    }
    EXPECT_EQ(count, 1);
}

TEST(SceneWindSystem, AddingAndSavingASecondGlobalWindKeepsOneWinnerAndOneWarning)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    const auto first = world.CreateEntity();
    world.AddComponentImmediate(first, Components::MakeSceneEntityTag("wind"));
    world.AddComponentImmediate(first, WindToward(0.0f, 8.0f));
    system.Update(world, 0.0f);

    const auto second = world.CreateEntity();
    world.AddComponentImmediate(second, WindToward(90.0f, 2.0f));
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const auto check = [&] {
        system.Update(world, 0.0f);
        ExpectVectorNear(Engine::Renderer::WindField::Read(world).SampleMean({}).Velocity,
                         {0.0f, 0.0f, 2.0f}, 1.0e-5f);
    };
    check();
    world.AddComponentImmediate(second, Components::MakeSceneEntityTag("wind_2"));
    check();
    Logger::Log::Flush();
    int warnings = 0;
    for (const auto& line : lines)
    {
        if (line.find("Wind Volume") == std::string::npos)
            continue;
        ++warnings;
        EXPECT_NE(line.find(std::format("entity {} applies", second.Index)), std::string::npos);
        EXPECT_NE(line.find("Saving"), std::string::npos);
    }
    EXPECT_EQ(warnings, 1);
}

TEST(SceneWindSystem, OnAPlanetTheWindFollowsThePlanetsSurface)
{
    ECS::World world;
    const ECS::EntityHandle planet = world.CreateEntity();
    Components::Terrain terrain;
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = 3000.0f;
    world.AddComponentImmediate(planet, terrain);
    Components::WorldTransform transform;
    transform.Position = Mathematics::WorldPosition{0.0, -3000.0, 0.0};
    world.AddComponentImmediate(planet, transform);
    const ECS::EntityHandle wind = world.CreateEntity();
    world.AddComponentImmediate(wind, WindToward(90.0f, 5.0f));

    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    const auto query = Engine::Renderer::WindField::Read(world);
    EXPECT_TRUE(query.Profile().Frame().IsPlanet());
    ExpectVectorNear(query.SampleMean({3000.0, -3000.0, 0.0}).Velocity, {0.0f, 5.0f, 0.0f}, 1.0e-4f);
}

// Of two planets, the wind follows the one that draws: the terrain that extraction visited first (DrawOrderFrame).
TEST(SceneWindSystem, OfTwoPlanetsTheWindFollowsTheOneThatDraws)
{
    ECS::World world;
    const auto addPlanet = [&world](uint32 drawOrderFrame, const Mathematics::WorldPosition& center)
    {
        const ECS::EntityHandle planet = world.CreateEntity();
        Components::Terrain terrain;
        terrain.Domain = Components::TerrainDomain::Spherical;
        terrain.PlanetRadius = 3000.0f;
        terrain.DrawOrderFrame = drawOrderFrame;
        world.AddComponentImmediate(planet, terrain);
        Components::WorldTransform transform;
        transform.Position = center;
        world.AddComponentImmediate(planet, transform);
    };
    const Mathematics::WorldPosition drawn{20000.0, 0.0, 0.0};
    addPlanet(7u, Mathematics::WorldPosition{});
    addPlanet(5u, drawn);
    world.AddComponentImmediate(world.CreateEntity(), WindToward(0.0f, 5.0f));

    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    EXPECT_EQ(Engine::Renderer::WindField::Read(world).Profile().Frame().PlanetCenter(), drawn);
}

TEST(SceneWindSystem, AValueOutOfRangeIsReplacedByTheNearestValidOne)
{
    ECS::World world;
    Components::WindVolume wind = WindToward(450.0f, 250.0f);
    wind.Turbulence = 2.0f;
    wind.GustScale = 0.0f;
    wind.LayerCount = 9;
    wind.Layers[0].BlowsToward = -90.0f;
    world.AddComponentImmediate(world.CreateEntity(), wind);

    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    const auto query = Engine::Renderer::WindField::Read(world);
    const Wind::WindSettings& settings = query.Profile().Settings();
    EXPECT_NEAR(settings.BlowsTowardDegrees, 90.0f, 0.0001f) << "a direction wraps";
    EXPECT_EQ(settings.SpeedMetersPerSecond, Components::kWindVolumeMaxSpeed);
    EXPECT_EQ(settings.Gustiness, 1.0f);
    EXPECT_EQ(settings.GustSizeMeters, Components::kWindVolumeMinGustSize);
    EXPECT_EQ(settings.LayerCount, Wind::kMaxWindLayers);
    EXPECT_EQ(settings.Layers[0].BlowsTowardDegrees, 270.0f) << "a negative direction wraps up";
}

// Reflected bounds agree with the limits applied when publishing the volume.
TEST(SceneWindSystem, ReflectedRangesMatchThePublishedBounds)
{
    struct ExpectedRange
    {
        ECS::ComponentTypeId Type;
        const char* Field;
        float Min;
        float Max;
    };
    const ECS::ComponentTypeId volumeType = ECS::GetComponentTypeId<Components::WindVolume>();
    const ECS::ComponentTypeId layer = ECS::GetComponentTypeId<Components::WindVolumeLayer>();
    const ExpectedRange ranges[] = {
        {volumeType, "Speed", 0.0f, Components::kWindVolumeMaxSpeed},
        {volumeType, "Turbulence", 0.0f, 1.0f},
        {volumeType, "GustScale", Components::kWindVolumeMinGustSize, Components::kWindVolumeMaxGustSize},
        {volumeType, "LayerCount", 0.0f, static_cast<float>(Components::kMaxWindVolumeLayers)},
        {layer, "Speed", 0.0f, Components::kWindVolumeMaxSpeed},
    };
    for (const ExpectedRange& range : ranges)
    {
        const ECS::FieldInfo* field = ECS::ComponentFieldRegistry::FindField(range.Type, range.Field);
        ASSERT_NE(field, nullptr) << range.Field;
        EXPECT_TRUE(field->HasRange) << range.Field;
        EXPECT_EQ(field->MinValue, range.Min) << range.Field;
        EXPECT_EQ(field->MaxValue, range.Max) << range.Field;
    }
    for (const ECS::ComponentTypeId type : {volumeType, layer})
    {
        const ECS::FieldInfo* direction = ECS::ComponentFieldRegistry::FindField(type, type == layer ? "BlowsToward" : "DirectionX");
        ASSERT_NE(direction, nullptr);
        EXPECT_FALSE(direction->HasRange) << "a direction wraps";
    }
}

// The gusts move with the air on the animation clock. After ten seconds of wind, a half turn and one
// sixtieth of a second move each gust by a few centimeters, not by the air's whole travel.
TEST(SceneWindSystem, TheGustsMoveWithTheAirAndDoNotJumpWhenTheWindTurns)
{
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, WindToward(0.0f, 8.0f));
    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    const std::vector<float> start = GustFactors(world);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto before = Engine::Renderer::WindField::Read(world);
    const auto travel = before.Profile().GustTravel();
    EXPECT_NEAR(travel.x * before.Profile().Settings().GustSizeMeters, 80.0f, 0.001f);
    EXPECT_NEAR(travel.y, 0.0f, 0.001f);
    const std::vector<float> beforeTurn = GustFactors(world);
    EXPECT_NE(start, beforeTurn) << "the gusts move with the air";

    *world.GetComponentForWrite<Components::WindVolume>(entity) = WindToward(180.0f, 8.0f);
    AdvanceWindClock(1.0f / 60.0f);
    system.Update(world, 1.0f / 60.0f);
    const auto after = Engine::Renderer::WindField::Read(world).Profile().GustTravel();
    EXPECT_NEAR((travel.x - after.x) * before.Profile().Settings().GustSizeMeters, 8.0f / 60.0f, 0.001f);
    EXPECT_NEAR(after.y, 0.0f, 0.001f);
    const std::vector<float> afterTurn = GustFactors(world);
    for (size_t index = 0; index < beforeTurn.size(); ++index)
        EXPECT_NEAR(afterTurn[index], beforeTurn[index], 0.01f) << "point " << index;
}

TEST(SceneWindSystem, GlobalVolumeDrivesGameplayAndLocalShelterOnlyCalmsItsInterior)
{
    ECS::World world;
    const auto global = world.CreateEntity();
    Components::WindVolume wind;
    wind.IsGlobal = true;
    wind.DirectionX = 1.0f;
    wind.DirectionZ = 0.0f;
    wind.Speed = 6.0f;
    wind.Turbulence = 0.0f;
    world.AddComponentImmediate(global, wind);
    world.AddComponentImmediate(global, Components::WorldTransform{});
    const auto shelter = world.CreateEntity();
    wind.IsGlobal = false;
    wind.Priority = 1;
    wind.Speed = 0.0f;
    world.AddComponentImmediate(shelter, wind);
    world.AddComponentImmediate(shelter, Components::WorldTransform{});

    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    const auto query = Engine::Renderer::WindField::Read(world);
    ExpectVectorNear(query.SampleMean({20.0, 0.0, 0.0}).Velocity, {6.0f, 0.0f, 0.0f}, 1.0e-5f);
    ExpectVectorNear(query.SampleNow({}), {}, 1.0e-5f);
}

TEST(SceneWindSystem, AReadKeepsItsFrameWhileAShelterMovesAndAfterTheWorldCloses)
{
    Engine::Renderer::WindField retained;
    {
        ECS::World world;
        WindECS::SceneWindSystem system;
        world.AddComponentImmediate(world.CreateEntity(), WindToward(0.0f, 8.0f));
        const auto entity = world.CreateEntity();
        auto shelter = WindToward(0.0f, 0.0f);
        shelter.IsGlobal = false;
        shelter.Priority = 2;
        world.AddComponentImmediate(entity, shelter);
        world.AddComponentImmediate(entity, Components::WorldTransform{});
        system.Update(world, 0.0f);
        retained = Engine::Renderer::WindField::Read(world);

        const Mathematics::WorldPosition moved{30.0, 0.0, 0.0};
        world.GetComponentForWrite<Components::WorldTransform>(entity)->Position = moved;
        system.Update(world, 0.0f);
        const auto next = Engine::Renderer::WindField::Read(world);
        EXPECT_FLOAT_EQ(next.SampleMean({}).Velocity.x, 8.0f);
        EXPECT_FLOAT_EQ(next.SampleMean(moved).Velocity.x, 0.0f);
        EXPECT_FLOAT_EQ(retained.SampleMean(moved).Velocity.x, 8.0f);

        ECS::Entity(&world, entity).SetEnabled<Components::WindVolume>(false);
        system.Update(world, 0.0f);
        EXPECT_FLOAT_EQ(Engine::Renderer::WindField::Read(world).SampleMean(moved).Velocity.x, 8.0f);
        EXPECT_FLOAT_EQ(next.SampleMean(moved).Velocity.x, 0.0f);
    }
    EXPECT_FLOAT_EQ(retained.SampleMean({}).Velocity.x, 0.0f);
    EXPECT_FLOAT_EQ(retained.SampleMean({30.0, 0.0, 0.0}).Velocity.x, 8.0f);
}

TEST(SceneWindSystem, GlobalOverrideIsPackedOnceAndLocalTravelSurvivesATurn)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    world.AddComponentImmediate(world.CreateEntity(), WindToward(90.0f, 18.0f));
    world.AddComponentImmediate(world.CreateEntity(), WindToward(0.0f, 8.0f));
    auto zone = WindToward(0.0f, 4.0f);
    zone.IsGlobal = false;
    zone.BlendMode = Components::WindVolumeBlendMode::Additive;
    zone.GustScale = 20.0f;
    zone.Priority = 1;
    zone.GustSeed = 7.0f;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, zone);
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    system.Update(world, 0.0f);
    AdvanceWindClock(0.25f);
    system.Update(world, 0.25f);
    const auto field = Engine::Renderer::WindField::Read(world);
    std::vector<Rendering::WindVolumeGPU> overlays;
    field.ExtractOverlays({}, overlays);
    ASSERT_EQ(overlays.size(), 1u);
    EXPECT_FLOAT_EQ(field.Profile().SampleMean({}).Velocity.x, 8.0f);
    EXPECT_FLOAT_EQ(field.SampleMean({}).Velocity.x, 12.0f);
    EXPECT_NEAR(overlays.front().Mode.y, 0.05f, 1.0e-5f);
    EXPECT_FLOAT_EQ(overlays.front().Mode.w, zone.GustSeed);
    EXPECT_FLOAT_EQ(overlays.front().Gust.x, zone.Turbulence);
    EXPECT_FLOAT_EQ(overlays.front().Gust.y, 0.0f); // Travel already includes the frequency. This slot is padding.
    EXPECT_FLOAT_EQ(overlays.front().Gust.z, zone.GustScale);
    zone.DirectionX = 0.0f;
    zone.DirectionZ = 1.0f;
    *world.GetComponentForWrite<Components::WindVolume>(entity) = zone;
    AdvanceWindClock(0.25f);
    system.Update(world, 0.25f);
    Engine::Renderer::WindField::Read(world).ExtractOverlays({}, overlays);
    ASSERT_EQ(overlays.size(), 1u);
    EXPECT_NEAR(overlays.front().Mode.y, 0.05f, 1.0e-5f);
    EXPECT_NEAR(overlays.front().Mode.z, 0.05f, 1.0e-5f);
}

TEST(SceneWindSystem, PublishingAndSamplingAWarmFieldAllocatesNothing)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    auto global = WindToward(0.0f, 8.0f);
    global.LayerCount = 4;
    world.AddComponentImmediate(world.CreateEntity(), global);
    const auto tied = world.CreateEntity();
    world.AddComponentImmediate(tied, Components::MakeName("Seaside"));
    world.AddComponentImmediate(tied, global);
    for (int i = 0; i < 8; ++i)
    {
        auto volume = WindToward(90.0f, 3.0f);
        volume.IsGlobal = false;
        volume.Priority = 1;
        const auto entity = world.CreateEntity();
        world.AddComponentImmediate(entity, volume);
        world.AddComponentImmediate(entity, Components::WorldTransform{});
    }
    std::vector<Rendering::WindVolumeGPU> overlays;
    const auto step = [&] {
        system.Update(world, 0.0f);
        const auto field = Engine::Renderer::WindField::Read(world);
        field.ExtractOverlays({}, overlays);
        float32 total = 0.0f;
        for (int i = 0; i < 128; ++i)
        {
            const Mathematics::WorldPosition point{i * 0.1, 0.0, 0.0};
            const auto travel = field.SampleGlobalTravel(point);
            const auto localMean = field.SampleGlobalMeanAtHeight(static_cast<float32>(i) * 10.0f);
            const auto localTravel = field.SampleGlobalTravelAtHeight(static_cast<float32>(i) * 10.0f);
            total += field.SampleNow(point).Length() + field.SampleMean(point).Velocity.x +
                     localMean.Velocity.x + static_cast<float32>(travel.X + travel.Y + travel.Z) +
                     static_cast<float32>(localTravel.X + localTravel.Y + localTravel.Z);
        }
        return total;
    };
    for (int i = 0; i < 4; ++i)
        EXPECT_GT(step(), 0.0f);
    using Engine::Renderer::WindFieldPublisher;
    const auto warning = WindFieldPublisher::GetOverrideWarning(world, tied);
    ASSERT_NE(warning, nullptr);
    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    const auto total = step();
    const auto after = WindFieldPublisher::GetOverrideWarning(world, tied);
    const auto count = allocations.Count();
    EXPECT_GT(total, 0.0f);
    EXPECT_EQ(warning, after);
    EXPECT_EQ(overlays.size(), 8u);
    EXPECT_EQ(count, 0u);
}

TEST(SceneWindSystem, RestoringASnapshotRetiresTheFieldButKeepsExistingReadsAlive)
{
    ECS::World world;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, WindToward(0.0f, 5.0f));
    const auto saved = world.SerializeWorld();
    world.GetComponentForWrite<Components::WindVolume>(entity)->Speed = 12.0f;
    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    const auto previous = Engine::Renderer::WindField::Read(world);
    world.DeserializeWorld(saved);
    EXPECT_FALSE(Engine::Renderer::WindField::Read(world).IsPublished());
    system.Update(world, 0.0f);
    EXPECT_FLOAT_EQ(Engine::Renderer::WindField::Read(world).SampleMean({}).Velocity.x, 5.0f);
    EXPECT_FLOAT_EQ(previous.SampleMean({}).Velocity.x, 12.0f);
    std::vector<Rendering::WindVolumeGPU> overlays;
    Engine::Renderer::WindField::Read(world).ExtractOverlays({}, overlays);
    EXPECT_TRUE(overlays.empty());
}

TEST(SceneWindSystem, TheRenderedShelterFollowsTheCurrentTransform)
{
    ECS::World world;
    ECS::SystemManager systems;
    ECS::SystemScheduleBuilder schedule;
    Engine::Renderer::AddTransformHierarchyToSchedule(schedule, {});
    WindECS::AddWindSystemsToSchedule(schedule);
    schedule.BuildAndRegisterWithWaves(systems);
    world.AddComponentImmediate(world.CreateEntity(), WindToward(0.0f, 8.0f));
    const auto entity = world.CreateEntity();
    auto shelter = WindToward(0.0f, 0.0f);
    shelter.IsGlobal = false;
    shelter.Priority = 1;
    world.AddComponentImmediate(entity, shelter);
    world.AddComponentImmediate(entity, Components::Transform{});
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    systems.Update(world, 0.016f);
    const Mathematics::WorldPosition moved{10.0, 0.0, 0.0};
    *world.GetComponentForWrite<Components::Transform>(entity) =
        Components::Transform::FromTRS(moved, {}, {1.0f, 1.0f, 1.0f});
    systems.Update(world, 0.016f);
    ASSERT_EQ(world.GetComponent<Components::WorldTransform>(entity)->GetPosition(), moved);
    const auto field = Engine::Renderer::WindField::Read(world);
    EXPECT_FLOAT_EQ(field.SampleMean({}).Velocity.x, 8.0f);
    EXPECT_FLOAT_EQ(field.SampleMean(moved).Velocity.x, 0.0f);
    std::vector<Rendering::WindVolumeGPU> overlays;
    field.ExtractOverlays({}, overlays);
    ASSERT_EQ(overlays.size(), 1u);
    EXPECT_FLOAT_EQ(overlays[0].CenterShape.x, 10.0f);
}

TEST(SceneWindSystem, GlobalTravelIntegratesEachHeightLayerAndIgnoresLocalOverrides)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    auto global = WindToward(0.0f, 4.0f);
    global.Layers[0] = {1000.0f, 90.0f, 10.0f};
    global.Layers[1] = {500.0f, 180.0f, 20.0f};
    global.LayerCount = 2;
    world.AddComponentImmediate(world.CreateEntity(), global);

    auto local = WindToward(0.0f, 50.0f);
    local.IsGlobal = false;
    local.Priority = 5;
    const auto localEntity = world.CreateEntity();
    world.AddComponentImmediate(localEntity, local);
    Components::WorldTransform localTransform;
    localTransform.Position = Mathematics::WorldPosition{0.0, 500.0, 0.0};
    world.AddComponentImmediate(localEntity, localTransform);

    system.Update(world, 0.0f);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto field = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, -10.0, 0.0}), {40.0, 0.0, 0.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, 250.0, 0.0}), {-80.0, 0.0, 0.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, 500.0, 0.0}), {-200.0, 0.0, 0.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, 750.0, 0.0}), {-100.0, 0.0, 50.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, 1000.0, 0.0}), {0.0, 0.0, 100.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, 4000.0, 0.0}), {0.0, 0.0, 100.0}, 1.0e-3);
}

TEST(SceneWindSystem, GlobalTravelStaysContinuousAcrossWindTurnsLayerEditsAndCrossfades)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    auto global = WindToward(0.0f, 8.0f);
    global.Layers[0] = {1000.0f, 90.0f, 16.0f};
    global.LayerCount = 1;
    const auto first = world.CreateEntity();
    world.AddComponentImmediate(first, global);

    system.Update(world, 0.0f);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto beforeTurn = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(beforeTurn.SampleGlobalTravel({0.0, 0.0, 0.0}), {80.0, 0.0, 0.0}, 1.0e-3);
    ExpectTravelNear(beforeTurn.SampleGlobalTravel({0.0, 500.0, 0.0}), {40.0, 0.0, 80.0}, 1.0e-3);
    ExpectTravelNear(beforeTurn.SampleGlobalTravel({0.0, 1000.0, 0.0}), {0.0, 0.0, 160.0}, 1.0e-3);

    // Reverse the upper layer and step one 60 Hz frame: travel moves smoothly instead of jumping.
    auto* editable = world.GetComponentForWrite<Components::WindVolume>(first);
    editable->Layers[0].BlowsToward = 270.0f;
    AdvanceWindClock(1.0f / 60.0f);
    system.Update(world, 1.0f / 60.0f);
    const auto afterTurn = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(afterTurn.SampleGlobalTravel({0.0, 1000.0, 0.0}), {0.0, 0.0, 160.0 - 16.0 / 60.0}, 1.0e-3);
    const auto midBeforeAdd = afterTurn.SampleGlobalTravel({0.0, 500.0, 0.0});

    // Add a new layer at 500 m: travel continues from the previous interpolated travel there.
    editable = world.GetComponentForWrite<Components::WindVolume>(first);
    editable->Layers[1] = {500.0f, 0.0f, 12.0f};
    editable->LayerCount = 2;
    for (int frame = 0; frame < 4; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto afterAdd = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(afterAdd.SampleGlobalTravel({0.0, 500.0, 0.0}),
                     {midBeforeAdd.X + 12.0, midBeforeAdd.Y, midBeforeAdd.Z}, 1.0e-3);

    // Cross-fade in a second global override at weight 0.5: integrates the blended velocity without warping.
    const auto topBeforeBlend = afterAdd.SampleGlobalTravel({0.0, 1000.0, 0.0});
    auto secondWind = WindToward(0.0f, 20.0f);
    secondWind.Priority = 1;
    secondWind.Weight = 0.5f;
    const auto second = world.CreateEntity();
    world.AddComponentImmediate(second, secondWind);
    for (int frame = 0; frame < 8; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto afterBlend = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(afterBlend.SampleGlobalTravel({0.0, 1000.0, 0.0}),
                     {topBeforeBlend.X + 20.0, topBeforeBlend.Y, topBeforeBlend.Z - 16.0}, 1.0e-3);

    // Turning off every global wind holds the accumulated travel instead of resetting to zero.
    const auto held = afterBlend.SampleGlobalTravel({0.0, 1000.0, 0.0});
    ECS::Entity(&world, first).SetEnabled<Components::WindVolume>(false);
    ECS::Entity(&world, second).SetEnabled<Components::WindVolume>(false);
    for (int frame = 0; frame < 8; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    ExpectTravelNear(Engine::Renderer::WindField::Read(world).SampleGlobalTravel({0.0, 1000.0, 0.0}), held, 1.0e-6);
}

TEST(SceneWindSystem, GlobalTravelStaysContinuousAcrossKnotMovesRemovalsAndDisappearingOverlays)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    auto global = WindToward(0.0f, 8.0f);
    global.Layers[0] = {2050.0f, 0.0f, 20.0f};
    global.Layers[1] = {3000.0f, 0.0f, 8.0f};
    global.LayerCount = 2;
    const auto baseEntity = world.CreateEntity();
    world.AddComponentImmediate(baseEntity, global);

    system.Update(world, 0.0f);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto beforeEdit = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(beforeEdit.SampleGlobalTravel({0.0, 2050.0, 0.0}), {200.0, 0.0, 0.0}, 1.0e-3);
    const auto priorAt2550 = beforeEdit.SampleGlobalTravel({0.0, 2550.0, 0.0});

    // Unchanged publish with zero elapsed time keeps travel identical.
    AdvanceWindClock(0.0f);
    system.Update(world, 0.0f);
    ExpectTravelNear(Engine::Renderer::WindField::Read(world).SampleGlobalTravel({0.0, 2050.0, 0.0}),
                     {200.0, 0.0, 0.0}, 1.0e-6);

    // Move the 2050 m knot to 2550 m with zero elapsed time: travel at 2050 m stays at 200 m.
    auto* editable = world.GetComponentForWrite<Components::WindVolume>(baseEntity);
    editable->Layers[0].Height = 2550.0f;
    AdvanceWindClock(0.0f);
    system.Update(world, 0.0f);
    const auto afterMoveZeroDt = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(afterMoveZeroDt.SampleGlobalTravel({0.0, 2050.0, 0.0}), {200.0, 0.0, 0.0}, 1.0e-6);
    ExpectTravelNear(afterMoveZeroDt.SampleGlobalTravel({0.0, 2550.0, 0.0}), priorAt2550, 1.0e-6);

    // Nonzero step after moving the knot integrates the new velocity profile smoothly from prior travel.
    for (int frame = 0; frame < 4; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto afterMoveStep = Engine::Renderer::WindField::Read(world);
    const float64 expectedVelAt2050 = 8.0 + (20.0 - 8.0) * (2050.0 / 2550.0);
    ExpectTravelNear(afterMoveStep.SampleGlobalTravel({0.0, 2050.0, 0.0}),
                     {200.0 + expectedVelAt2050, 0.0, 0.0}, 1.0e-3);
    ExpectTravelNear(afterMoveStep.SampleGlobalTravel({0.0, 2550.0, 0.0}),
                     {priorAt2550.X + 20.0, 0.0, 0.0}, 1.0e-3);

    // Remove upper layers with zero elapsed time: travel at 2050 m and 2550 m stays unchanged.
    const auto beforeRemove2050 = afterMoveStep.SampleGlobalTravel({0.0, 2050.0, 0.0});
    const auto beforeRemove2550 = afterMoveStep.SampleGlobalTravel({0.0, 2550.0, 0.0});
    editable = world.GetComponentForWrite<Components::WindVolume>(baseEntity);
    editable->LayerCount = 0;
    AdvanceWindClock(0.0f);
    system.Update(world, 0.0f);
    const auto afterRemoveZeroDt = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(afterRemoveZeroDt.SampleGlobalTravel({0.0, 2050.0, 0.0}), beforeRemove2050, 1.0e-6);
    ExpectTravelNear(afterRemoveZeroDt.SampleGlobalTravel({0.0, 2550.0, 0.0}), beforeRemove2550, 1.0e-6);

    // Subsequent nonzero step advances every height by ground speed (8 m/s) from its preserved travel.
    for (int frame = 0; frame < 4; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto afterRemoveStep = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(afterRemoveStep.SampleGlobalTravel({0.0, 2050.0, 0.0}),
                     {beforeRemove2050.X + 8.0, 0.0, 0.0}, 1.0e-3);
    ExpectTravelNear(afterRemoveStep.SampleGlobalTravel({0.0, 2550.0, 0.0}),
                     {beforeRemove2550.X + 8.0, 0.0, 0.0}, 1.0e-3);

    // Add a global additive overlay with its own height bend at 1500 m, integrate, then remove it.
    auto overlay = WindToward(90.0f, 0.0f);
    overlay.BlendMode = Components::WindVolumeBlendMode::Additive;
    overlay.Priority = 1;
    overlay.Layers[0] = {1500.0f, 90.0f, 12.0f};
    overlay.Layers[1] = {2000.0f, 90.0f, 0.0f};
    overlay.LayerCount = 2;
    const auto overlayEntity = world.CreateEntity();
    world.AddComponentImmediate(overlayEntity, overlay);
    for (int frame = 0; frame < 8; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto beforeOverlayGone = Engine::Renderer::WindField::Read(world).SampleGlobalTravel({0.0, 1500.0, 0.0});
    EXPECT_NEAR(beforeOverlayGone.Z, 24.0, 1.0e-3);

    world.DestroyEntityImmediate(overlayEntity);
    AdvanceWindClock(0.0f);
    system.Update(world, 0.0f);
    ExpectTravelNear(Engine::Renderer::WindField::Read(world).SampleGlobalTravel({0.0, 1500.0, 0.0}),
                     beforeOverlayGone, 1.0e-6);
    ExpectTravelNear(Engine::Renderer::WindField::Read(world).SampleGlobalTravelAtHeight(1500.0f),
                     beforeOverlayGone, 1.0e-6);
    for (int frame = 0; frame < 4; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    ExpectTravelNear(Engine::Renderer::WindField::Read(world).SampleGlobalTravel({0.0, 1500.0, 0.0}),
                     {beforeOverlayGone.X + 8.0, beforeOverlayGone.Y, beforeOverlayGone.Z}, 1.0e-3);
}

TEST(SceneWindSystem, GlobalHeightProfileBlendsOverridesAndAdditivesAtNegativeAndTiedHeights)
{
    ECS::World world;
    WindECS::SceneWindSystem system;

    // Base global override with negative height, tied layers at 500 m, and distinct turbulence.
    auto base = WindToward(0.0f, 4.0f);
    base.Turbulence = 0.2f;
    base.Layers[0] = {-100.0f, 180.0f, 6.0f};
    base.Layers[1] = {500.0f, 0.0f, 10.0f};
    base.Layers[2] = {500.0f, 0.0f, 20.0f};
    base.LayerCount = 3;
    world.AddComponentImmediate(world.CreateEntity(), base);

    // Global additive overlay at priority 1 blowing north with its own height ramp.
    auto additive = WindToward(90.0f, 2.0f);
    additive.BlendMode = Components::WindVolumeBlendMode::Additive;
    additive.Priority = 1;
    additive.Turbulence = 0.8f;
    additive.Layers[0] = {500.0f, 90.0f, 8.0f};
    additive.LayerCount = 1;
    world.AddComponentImmediate(world.CreateEntity(), additive);

    // Global partial override at priority 2 (weight 0.5) blowing west at 10 m/s.
    auto partial = WindToward(180.0f, 10.0f);
    partial.BlendMode = Components::WindVolumeBlendMode::Override;
    partial.Priority = 2;
    partial.Weight = 0.5f;
    partial.Turbulence = 0.5f;
    world.AddComponentImmediate(world.CreateEntity(), partial);

    // Local spatial override must be excluded from global height queries.
    auto local = WindToward(270.0f, 50.0f);
    local.IsGlobal = false;
    local.Priority = 10;
    const auto localEntity = world.CreateEntity();
    world.AddComponentImmediate(localEntity, local);
    world.AddComponentImmediate(localEntity, Components::WorldTransform{});

    system.Update(world, 0.0f);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto field = Engine::Renderer::WindField::Read(world);

    // Negative height (-150 m): base (-6, 0, 0) + additive (0, 0, 2) = (-6, 0, 2);
    // 50% partial override (-10, 0, 0) -> (-8, 0, 1).
    const auto neg = field.SampleGlobalMeanAtHeight(-150.0f);
    EXPECT_NEAR(neg.Velocity.x, -8.0f, 1.0e-4f);
    EXPECT_NEAR(neg.Velocity.y, 0.0f, 1.0e-4f);
    EXPECT_NEAR(neg.Velocity.z, 1.0f, 1.0e-4f);
    EXPECT_NEAR(neg.Gustiness, field.SampleGlobalMean({0.0, -150.0, 0.0}).Gustiness, 1.0e-5f);
    ExpectTravelNear(field.SampleGlobalTravelAtHeight(-150.0f), {-80.0, 0.0, 10.0}, 1.0e-3);

    // Just below tied layer (499.9 m approaches base 10 east + additive 8 north -> 50% with -10 east -> (0, 0, 4)).
    const auto belowTie = field.SampleGlobalMeanAtHeight(499.9f);
    EXPECT_NEAR(belowTie.Velocity.x, 0.0f, 0.01f);
    EXPECT_NEAR(belowTie.Velocity.z, 4.0f, 0.01f);
    ExpectTravelNear(field.SampleGlobalTravelAtHeight(499.9f), {0.0, 0.0, 40.0}, 0.1);

    // At tied layer (500 m): base steps to 20 east + additive 8 north -> 50% with -10 east -> (5, 0, 4).
    const auto atTie = field.SampleGlobalMeanAtHeight(500.0f);
    EXPECT_NEAR(atTie.Velocity.x, 5.0f, 1.0e-4f);
    EXPECT_NEAR(atTie.Velocity.z, 4.0f, 1.0e-4f);
    ExpectTravelNear(field.SampleGlobalTravelAtHeight(500.0f), {50.0, 0.0, 40.0}, 1.0e-3);
}

TEST(SceneWindSystem, GlobalTravelStaysBoundedWithZeroAllocationsUnderAnimatedLayerHeights)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    auto global = WindToward(0.0f, 8.0f);
    global.Layers[0] = {500.0f, 0.0f, 20.0f};
    global.Layers[1] = {3000.0f, 0.0f, 8.0f};
    global.LayerCount = 2;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, global);

    system.Update(world, 0.0f);
    // Warm past the 64-knot cap by moving the middle knot every frame for 100 frames.
    for (int frame = 0; frame < 100; ++frame)
    {
        world.GetComponentForWrite<Components::WindVolume>(entity)->Layers[0].Height =
            500.0f + static_cast<float32>(frame) * 15.0f;
        AdvanceWindClock(0.1f);
        system.Update(world, 0.1f);
    }

    const auto beforeSteadyAnim = Engine::Renderer::WindField::Read(world).SampleGlobalTravelAtHeight(1200.0f);
    EXPECT_GT(beforeSteadyAnim.X, 80.0);

    // Once capped, continuing to animate the knot height for another 60 frames allocates nothing and stays smooth.
    constexpr float32 kRemovedSpanHeight = 1002.5f; // Halfway between removed historic knots 995 m and 1010 m.
    const auto beforeBetweenRemoved = Engine::Renderer::WindField::Read(world).SampleGlobalTravelAtHeight(kRemovedSpanHeight);
    float64 analyticGainAt1200 = 0.0;
    float64 analyticGainBetweenRemoved = 0.0;
    const float64 stepSeconds = static_cast<float64>(0.1f);
    float64 previousAt1200 = beforeSteadyAnim.X;
    float64 maxFrameStepErrorAt1200 = 0.0;

    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    for (int frame = 100; frame < 160; ++frame)
    {
        const float32 knotHeight = 500.0f + static_cast<float32>(frame) * 15.0f;
        world.GetComponentForWrite<Components::WindVolume>(entity)->Layers[0].Height = knotHeight;
        AdvanceWindClock(0.1f);
        system.Update(world, 0.1f);

        const float64 expectedStepAt1200 =
            (8.0 + 12.0 * (1200.0 / static_cast<float64>(knotHeight))) * stepSeconds;
        const float64 expectedStepBetweenRemoved =
            (8.0 + 12.0 * (static_cast<float64>(kRemovedSpanHeight) / static_cast<float64>(knotHeight))) * stepSeconds;
        analyticGainAt1200 += expectedStepAt1200;
        analyticGainBetweenRemoved += expectedStepBetweenRemoved;

        const float64 currentAt1200 = Engine::Renderer::WindField::Read(world).SampleGlobalTravelAtHeight(1200.0f).X;
        maxFrameStepErrorAt1200 = std::max(maxFrameStepErrorAt1200, std::abs((currentAt1200 - previousAt1200) - expectedStepAt1200));
        previousAt1200 = currentAt1200;
    }
    EXPECT_EQ(allocations.Count(), 0u);

    const auto afterSteadyAnim = Engine::Renderer::WindField::Read(world).SampleGlobalTravelAtHeight(1200.0f);
    const auto afterBetweenRemoved = Engine::Renderer::WindField::Read(world).SampleGlobalTravelAtHeight(kRemovedSpanHeight);
    // Measured decimation error over frames 100..159 is ~0.034 m at 1200 m and ~0.034 m at 1002.5 m (max single eviction ~0.055 m).
    constexpr float64 kMeasuredDecimationToleranceMeters = 0.05;
    EXPECT_NEAR(afterSteadyAnim.X - beforeSteadyAnim.X, analyticGainAt1200, kMeasuredDecimationToleranceMeters);
    EXPECT_NEAR(afterBetweenRemoved.X - beforeBetweenRemoved.X, analyticGainBetweenRemoved, kMeasuredDecimationToleranceMeters);
    EXPECT_LT(maxFrameStepErrorAt1200, 0.06);
}

TEST(SceneWindSystem, LateZeroElapsedPublicationUpdatesVelocityWithoutJumpingTravel)
{
    ECS::World world;
    auto global = WindToward(0.0f, 8.0f);
    global.Layers[0] = {1000.0f, 0.0f, 20.0f};
    global.Layers[1] = {2000.0f, 0.0f, 8.0f};
    global.LayerCount = 2;
    const auto windEntity = world.CreateEntity();
    world.AddComponentImmediate(windEntity, global);

    ECS::SystemManager systems;
    ECS::SystemScheduleBuilder schedule;
    WindECS::AddWindSystemsToSchedule(schedule);
    Engine::Renderer::AddTransformHierarchyToSchedule(schedule, {"SceneWind"});
    schedule.BuildAndRegisterWithWaves(systems);

    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        systems.Update(world, 0.25f);
    }
    const auto beforeLateEdit = Engine::Renderer::WindField::Read(world);
    const auto travelBefore = beforeLateEdit.SampleGlobalTravelAtHeight(1000.0f);
    ASSERT_GT(travelBefore.X, 150.0);

    // Edit speed and remove upper layers, then run the schedule at zero elapsed time (late publication).
    auto* editable = world.GetComponentForWrite<Components::WindVolume>(windEntity);
    editable->Speed = 14.0f;
    editable->LayerCount = 0;
    AdvanceWindClock(0.0f);
    systems.Update(world, 0.0f);

    const auto afterLatePublish = Engine::Renderer::WindField::Read(world);
    EXPECT_FLOAT_EQ(afterLatePublish.SampleGlobalMeanAtHeight(1000.0f).Velocity.x, 14.0f);
    ExpectTravelNear(afterLatePublish.SampleGlobalTravelAtHeight(1000.0f), travelBefore, 1.0e-6);
}

TEST(SceneWindSystem, GlobalTravelMatchesLayerZeroStepAndCalmWorlds)
{
    ECS::World calmWorld;
    EXPECT_EQ(Engine::Renderer::WindField::Read(calmWorld).SampleGlobalTravel({0.0, 500.0, 0.0}).Length(), 0.0);
    WindECS::SceneWindSystem calmSystem;
    calmSystem.Update(calmWorld, 0.0f);
    for (int frame = 0; frame < 20; ++frame)
    {
        AdvanceWindClock(0.25f);
        calmSystem.Update(calmWorld, 0.25f);
    }
    EXPECT_EQ(Engine::Renderer::WindField::Read(calmWorld).SampleGlobalTravel({0.0, 500.0, 0.0}).Length(), 0.0);

    ECS::World world;
    WindECS::SceneWindSystem system;
    auto global = WindToward(0.0f, 4.0f);
    global.Layers[0] = {0.0f, 90.0f, 10.0f};
    global.Layers[1] = {-50.0f, 180.0f, 20.0f};
    global.LayerCount = 2;
    world.AddComponentImmediate(world.CreateEntity(), global);
    system.Update(world, 0.0f);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto field = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, 0.0, 0.0}), {0.0, 0.0, 100.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, 10.0, 0.0}), {0.0, 0.0, 100.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel({0.0, -10.0, 0.0}), {-8.0, 0.0, 0.0}, 1.0e-3);
}

TEST(SceneWindSystem, GlobalTravelFollowsAPlanetsSurfaceAndResetsOnRestore)
{
    ECS::World world;
    const ECS::EntityHandle planet = world.CreateEntity();
    Components::Terrain terrain;
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = 3000.0f;
    world.AddComponentImmediate(planet, terrain);
    Components::WorldTransform transform;
    transform.Position = Mathematics::WorldPosition{0.0, -3000.0, 0.0};
    world.AddComponentImmediate(planet, transform);

    auto global = WindToward(90.0f, 5.0f);
    global.Layers[0] = {1000.0f, 0.0f, 10.0f};
    global.LayerCount = 1;
    world.AddComponentImmediate(world.CreateEntity(), global);
    const auto saved = world.SerializeWorld();

    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }
    const auto field = Engine::Renderer::WindField::Read(world);
    const Mathematics::WorldPosition equator{3000.0, -3000.0, 0.0};
    const Mathematics::WorldPosition highEquator{4000.0, -3000.0, 0.0};
    const Mathematics::WorldPosition southEquator{0.0, -3000.0, 3000.0};
    const Mathematics::WorldPosition pole{0.0, 0.0, 0.0};
    const Mathematics::WorldPosition highPole{0.0, 1000.0, 0.0};
    const Mathematics::WorldPosition underground{0.0, -3000.0, 0.0};
    ExpectTravelNear(field.SampleGlobalTravel(equator),
                     Mathematics::Vector3F64(field.SampleGlobalMean(equator).Velocity) * 10.0, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel(highEquator),
                     Mathematics::Vector3F64(field.SampleGlobalMean(highEquator).Velocity) * 10.0, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel(southEquator),
                     Mathematics::Vector3F64(field.SampleGlobalMean(southEquator).Velocity) * 10.0, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravel(pole), {0.0, 0.0, 0.0}, 1.0e-6);
    ExpectTravelNear(field.SampleGlobalTravel(highPole), {0.0, 0.0, 0.0}, 1.0e-6);
    ExpectTravelNear(field.SampleGlobalTravel(underground), {0.0, 0.0, 0.0}, 1.0e-6);

    // Height-only queries report local (East, Up, North) independent of planet poles or underground origins.
    const auto localGroundMean = field.SampleGlobalMeanAtHeight(0.0f);
    const auto localHighMean = field.SampleGlobalMeanAtHeight(1000.0f);
    EXPECT_NEAR(localGroundMean.Velocity.x, 0.0f, 1.0e-4f);
    EXPECT_NEAR(localGroundMean.Velocity.z, 5.0f, 1.0e-4f);
    EXPECT_NEAR(localHighMean.Velocity.x, 10.0f, 1.0e-4f);
    EXPECT_NEAR(localHighMean.Velocity.z, 0.0f, 1.0e-4f);
    ExpectTravelNear(field.SampleGlobalTravelAtHeight(0.0f), {0.0, 0.0, 50.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravelAtHeight(1000.0f), {100.0, 0.0, 0.0}, 1.0e-3);

    world.DeserializeWorld(saved);
    system.Update(world, 0.0f);
    ExpectTravelNear(Engine::Renderer::WindField::Read(world).SampleGlobalTravel(equator), {0.0, 0.0, 0.0}, 1.0e-6);
    ExpectTravelNear(Engine::Renderer::WindField::Read(world).SampleGlobalTravelAtHeight(1000.0f), {0.0, 0.0, 0.0}, 1.0e-6);
    ExpectTravelNear(field.SampleGlobalTravel(equator), {0.0, 50.0, 0.0}, 1.0e-3);
    ExpectTravelNear(field.SampleGlobalTravelAtHeight(1000.0f), {100.0, 0.0, 0.0}, 1.0e-3);
}

namespace
{

class SetWindSpeed : public ECS::ISystem
{
public:
    explicit SetWindSpeed(ECS::EntityHandle volume) : m_Volume(volume) {}
    const char* GetName() const override { return "SetWindSpeed"; }
    void Update(ECS::World& world, float32) override
    {
        world.GetComponentForWrite<Components::WindVolume>(m_Volume)->Speed += 1.0f;
    }

private:
    ECS::EntityHandle m_Volume;
};

class SetWindId : public ECS::ISystem
{
public:
    explicit SetWindId(ECS::EntityHandle volume) : m_Volume(volume) {}
    const char* GetName() const override { return "SetWindId"; }
    void Update(ECS::World& world, float32) override
    {
        *world.GetComponentForWrite<Components::SceneEntityTag>(m_Volume) = Components::MakeSceneEntityTag("west");
    }

private:
    ECS::EntityHandle m_Volume;
};

} // namespace

TEST(SceneWindSystem, ChangingOnlyASavedIdReordersOverridesBeforeExtraction)
{
    ECS::World world;
    const auto wind = world.CreateEntity();
    const auto other = world.CreateEntity();
    world.AddComponentImmediate(wind, WindToward(0.0f, 5.0f));
    world.AddComponentImmediate(wind, Components::MakeSceneEntityTag("breeze"));
    world.AddComponentImmediate(other, WindToward(0.0f, 8.0f));
    world.AddComponentImmediate(other, Components::MakeSceneEntityTag("north"));
    ECS::SystemManager systems;
    ECS::SystemScheduleBuilder schedule;
    WindECS::AddWindSystemsToSchedule(schedule);
    schedule.Add<SetWindId>("SetWindId", ECS::SystemPhase::Early, 1, {"SceneWind"}, wind);
    Engine::Renderer::AddTransformHierarchyToSchedule(schedule, {"SetWindId"});
    schedule.BuildAndRegisterWithWaves(systems);
    systems.Update(world, 0.016f);
    EXPECT_FLOAT_EQ(Engine::Renderer::WindField::Read(world).SampleMean({}).Velocity.x, 5.0f);
}

TEST(SceneWindSystem, AGlobalEditWithoutATransformReachesThisFramesExtraction)
{
    ECS::World world;
    const auto wind = world.CreateEntity();
    world.AddComponentImmediate(wind, WindToward(0.0f, 5.0f));
    ECS::SystemManager systems;
    ECS::SystemScheduleBuilder schedule;
    WindECS::AddWindSystemsToSchedule(schedule);
    schedule.Add<SetWindSpeed>("SetWindSpeed", ECS::SystemPhase::Early, 1, {"SceneWind"}, wind);
    Engine::Renderer::AddTransformHierarchyToSchedule(schedule, {"SetWindSpeed"});
    schedule.BuildAndRegisterWithWaves(systems);
    systems.Update(world, 0.016f);
    EXPECT_FLOAT_EQ(Engine::Renderer::WindField::Read(world).SampleMean({}).Velocity.x, 6.0f);
}

TEST(SceneWindSystem, TheRenderedFieldFollowsThePlanetWhenOnlyItsTransformMoves)
{
    ECS::World world;
    ECS::SystemManager systems;
    ECS::SystemScheduleBuilder schedule;
    Engine::Renderer::AddTransformHierarchyToSchedule(schedule, {});
    WindECS::AddWindSystemsToSchedule(schedule);
    schedule.BuildAndRegisterWithWaves(systems);
    world.AddComponentImmediate(world.CreateEntity(), WindToward(0.0f, 8.0f));
    const auto planet = world.CreateEntity();
    Components::Terrain terrain;
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = 3000.0f;
    world.AddComponentImmediate(planet, terrain);
    world.AddComponentImmediate(planet, Components::Transform{});
    world.AddComponentImmediate(planet, Components::WorldTransform{});
    systems.Update(world, 0.016f);
    const Mathematics::WorldPosition moved{0.0, 0.0, 3000.0};
    *world.GetComponentForWrite<Components::Transform>(planet) =
        Components::Transform::FromTRS(moved, {}, {1.0f, 1.0f, 1.0f});
    systems.Update(world, 0.016f);
    ASSERT_EQ(world.GetComponent<Components::WorldTransform>(planet)->GetPosition(), moved);
    const auto field = Engine::Renderer::WindField::Read(world);
    EXPECT_EQ(field.Profile().Frame().PlanetCenter(), moved);
    EXPECT_FLOAT_EQ(field.SampleMean({}).Velocity.x, 8.0f);
}

namespace
{

// Simulation depends on terrain extraction, which consumes the wind. The scheduler
// drops this edge if the wind itself waits for the post-simulation pose.
class SampleWindDuringSimulation : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;
    SampleWindDuringSimulation(ECS::EntityHandle wind, float32* sample) : m_Wind(wind), m_Sample(sample) {}
    const char* GetName() const override { return "SampleWindDuringSimulation"; }
    void Update(ECS::World& world, float32) override
    {
        *m_Sample = world.GetComponent<Components::WindVolume>(m_Wind)->Speed;
    }

private:
    ECS::EntityHandle m_Wind;
    float32* m_Sample;
};

} // namespace

TEST(SceneWindSystem, TerrainCanConsumeWindBeforeSimulation)
{
    ECS::World world;
    const auto wind = world.CreateEntity();
    world.AddComponentImmediate(wind, WindToward(0.0f, 5.0f));
    float32 sample = -1.0f;
    ECS::SystemManager systems;
    ECS::SystemScheduleBuilder schedule;
    Engine::Renderer::AddTransformHierarchyToSchedule(schedule, {});
    WindECS::AddWindSystemsToSchedule(schedule);
    schedule.Add<SetWindSpeed>("TerrainExtraction", ECS::SystemPhase::Extraction, 2, {"WindPoses"}, wind);
    schedule.Add<SampleWindDuringSimulation>("PhysicsStep", ECS::SystemPhase::Early, 0,
                                             {"TerrainExtraction"}, wind, &sample);
    schedule.BuildAndRegisterWithWaves(systems);
    systems.Update(world, 2.0f / 60.0f);
    EXPECT_FLOAT_EQ(sample, 6.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::WindVolume>(wind)->Speed, 6.0f);
}

TEST(SceneWindSystem, GlobalTravelPreservesAdditiveCalmEndpointSemanticsWithoutLeakingShelter)
{
    const auto advanceTenSeconds = [](ECS::World& world, WindECS::SceneWindSystem& system)
    {
        system.Update(world, 0.0f);
        for (int frame = 0; frame < 40; ++frame)
        {
            AdvanceWindClock(0.25f);
            system.Update(world, 0.25f);
        }
        return Engine::Renderer::WindField::Read(world);
    };

    const auto makeBase = []()
    {
        return WindToward(0.0f, 8.0f);
    };

    // 1. Forward slope: 8 m/s +X base + 0.5-weight Additive (0 m/s at 0 m -> 10 m/s +X at 1000 m).
    {
        ECS::World world;
        WindECS::SceneWindSystem system;
        world.AddComponentImmediate(world.CreateEntity(), makeBase());
        auto overlay = WindToward(0.0f, 0.0f);
        overlay.BlendMode = Components::WindVolumeBlendMode::Additive;
        overlay.Priority = 1;
        overlay.Weight = 0.5f;
        overlay.Layers[0] = {1000.0f, 0.0f, 10.0f};
        overlay.LayerCount = 1;
        world.AddComponentImmediate(world.CreateEntity(), overlay);

        const auto field = advanceTenSeconds(world, system);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(-10.0f).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(0.0f).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(0.001f).Velocity, {8.0f, 0.0f, 0.0f}, 1.0e-3f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(500.0f).Velocity, {10.5f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(1000.0f).Velocity, {13.0f, 0.0f, 0.0f}, 1.0e-4f);

        ExpectTravelNear(field.SampleGlobalTravelAtHeight(-10.0f), {40.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(0.0f), {40.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(0.001f), {80.0, 0.0, 0.0}, 1.0e-2);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(500.0f), {105.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(1000.0f), {130.0, 0.0, 0.0}, 1.0e-3);
    }

    // 2. Reversed slope: 8 m/s +X base + 0.5-weight Additive (10 m/s +X at 0 m -> 0 m/s at 1000 m).
    {
        ECS::World world;
        WindECS::SceneWindSystem system;
        world.AddComponentImmediate(world.CreateEntity(), makeBase());
        auto overlay = WindToward(0.0f, 10.0f);
        overlay.BlendMode = Components::WindVolumeBlendMode::Additive;
        overlay.Priority = 1;
        overlay.Weight = 0.5f;
        overlay.Layers[0] = {1000.0f, 0.0f, 0.0f};
        overlay.LayerCount = 1;
        world.AddComponentImmediate(world.CreateEntity(), overlay);

        const auto field = advanceTenSeconds(world, system);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(0.0f).Velocity, {13.0f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(500.0f).Velocity, {10.5f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(999.999f).Velocity, {8.0f, 0.0f, 0.0f}, 1.0e-3f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(1000.0f).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(1010.0f).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);

        ExpectTravelNear(field.SampleGlobalTravelAtHeight(0.0f), {130.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(500.0f), {105.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(999.999f), {80.0, 0.0, 0.0}, 1.0e-2);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(1000.0f), {40.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(1010.0f), {40.0, 0.0, 0.0}, 1.0e-3);
    }

    // 3. Interior calm endpoint (V-shape): 10 m/s +X at 0 m -> 0 m/s at 500 m -> 10 m/s +X at 1000 m.
    {
        ECS::World world;
        WindECS::SceneWindSystem system;
        world.AddComponentImmediate(world.CreateEntity(), makeBase());
        auto overlay = WindToward(0.0f, 10.0f);
        overlay.BlendMode = Components::WindVolumeBlendMode::Additive;
        overlay.Priority = 1;
        overlay.Weight = 0.5f;
        overlay.Layers[0] = {500.0f, 0.0f, 0.0f};
        overlay.Layers[1] = {1000.0f, 0.0f, 10.0f};
        overlay.LayerCount = 2;
        world.AddComponentImmediate(world.CreateEntity(), overlay);

        const auto field = advanceTenSeconds(world, system);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(250.0f).Velocity, {10.5f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(499.999f).Velocity, {8.0f, 0.0f, 0.0f}, 1.0e-3f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(500.0f).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(500.001f).Velocity, {8.0f, 0.0f, 0.0f}, 1.0e-3f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(750.0f).Velocity, {10.5f, 0.0f, 0.0f}, 1.0e-4f);

        ExpectTravelNear(field.SampleGlobalTravelAtHeight(250.0f), {105.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(499.999f), {80.0, 0.0, 0.0}, 1.0e-2);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(500.0f), {40.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(500.001f), {80.0, 0.0, 0.0}, 1.0e-2);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(750.0f), {105.0, 0.0, 0.0}, 1.0e-3);
    }

    // 4. Opposing layer crossing (0 deg -> 180 deg at 10 m/s over 0..1000 m): no false shelter leak at midpoint.
    {
        ECS::World world;
        WindECS::SceneWindSystem system;
        world.AddComponentImmediate(world.CreateEntity(), makeBase());
        auto overlay = WindToward(0.0f, 10.0f);
        overlay.BlendMode = Components::WindVolumeBlendMode::Additive;
        overlay.Priority = 1;
        overlay.Weight = 0.5f;
        overlay.Layers[0] = {1000.0f, 180.0f, 10.0f};
        overlay.LayerCount = 1;
        world.AddComponentImmediate(world.CreateEntity(), overlay);

        const auto field = advanceTenSeconds(world, system);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(500.0f).Velocity, {8.0f, 0.0f, 0.0f}, 1.0e-3f);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(250.0f), {105.0, 0.0, 0.0}, 1.0e-2);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(500.0f), {80.0, 0.0, 0.0}, 1.0e-2);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(750.0f), {55.0, 0.0, 0.0}, 1.0e-2);
    }

    // 5. Override control: 8 m/s +X base + 0.5-weight Override (0 m/s at 0 m -> 10 m/s +X at 1000 m).
    {
        ECS::World world;
        WindECS::SceneWindSystem system;
        world.AddComponentImmediate(world.CreateEntity(), makeBase());
        auto overlay = WindToward(0.0f, 0.0f);
        overlay.BlendMode = Components::WindVolumeBlendMode::Override;
        overlay.Priority = 1;
        overlay.Weight = 0.5f;
        overlay.Layers[0] = {1000.0f, 0.0f, 10.0f};
        overlay.LayerCount = 1;
        world.AddComponentImmediate(world.CreateEntity(), overlay);

        const auto field = advanceTenSeconds(world, system);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(0.0f).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(500.0f).Velocity, {6.5f, 0.0f, 0.0f}, 1.0e-4f);
        ExpectVectorNear(field.SampleGlobalMeanAtHeight(1000.0f).Velocity, {9.0f, 0.0f, 0.0f}, 1.0e-4f);

        ExpectTravelNear(field.SampleGlobalTravelAtHeight(0.0f), {40.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(500.0f), {65.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(1000.0f), {90.0, 0.0, 0.0}, 1.0e-3);
    }
}

TEST(SceneWindSystem, GlobalTravelZeroDtRepublishPreservesFull64KnotHistory)
{
    const auto runRepro = [](float32 stepSeconds)
    {
        ECS::World world;
        WindECS::SceneWindSystem system;
        auto global = WindToward(0.0f, 8.0f);
        global.Layers[0] = {500.0f, 0.0f, 20.0f};
        global.Layers[1] = {3000.0f, 0.0f, 8.0f};
        global.LayerCount = 2;
        const auto entity = world.CreateEntity();
        world.AddComponentImmediate(entity, global);

        system.Update(world, 0.0f);
        for (int i = 0; i < 160; ++i)
        {
            world.GetComponentForWrite<Components::WindVolume>(entity)->Layers[0].Height =
                500.0f + static_cast<float32>(i) * 15.0f;
            float32 remaining = stepSeconds;
            while (remaining > 0.25f + 1.0e-5f)
            {
                AdvanceWindClock(0.25f);
                remaining -= 0.25f;
            }
            AdvanceWindClock(remaining);
            system.Update(world, stepSeconds);
        }

        constexpr float32 kSampleHeights[] = {0.0f, 500.0f, 1500.0f, 2030.0f, 2500.0f, 2900.0f, 3000.0f};
        Mathematics::Vector3F64 travelBefore[std::size(kSampleHeights)]{};
        float32 meanBeforeAt2900 = 0.0f;
        {
            const auto before = Engine::Renderer::WindField::Read(world);
            for (std::size_t h = 0; h < std::size(kSampleHeights); ++h)
                travelBefore[h] = before.SampleGlobalTravelAtHeight(kSampleHeights[h]);
            meanBeforeAt2900 = before.SampleGlobalMeanAtHeight(2900.0f).Velocity.x;
        }

        auto* editable = world.GetComponentForWrite<Components::WindVolume>(entity);
        editable->Layers[0].Height = 2900.0f;
        editable->Layers[0].Speed = 28.0f;
        {
            const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
            AdvanceWindClock(0.0f);
            system.Update(world, 0.0f);
            const auto after = Engine::Renderer::WindField::Read(world);
            EXPECT_EQ(allocations.Count(), 0u);
            EXPECT_NE(after.SampleGlobalMeanAtHeight(2900.0f).Velocity.x, meanBeforeAt2900);
            EXPECT_FLOAT_EQ(after.SampleGlobalMeanAtHeight(2900.0f).Velocity.x, 28.0f);
            for (std::size_t h = 0; h < std::size(kSampleHeights); ++h)
            {
                const auto travelAfter = after.SampleGlobalTravelAtHeight(kSampleHeights[h]);
                EXPECT_EQ(travelAfter.X, travelBefore[h].X) << "height " << kSampleHeights[h];
                EXPECT_EQ(travelAfter.Y, travelBefore[h].Y) << "height " << kSampleHeights[h];
                EXPECT_EQ(travelAfter.Z, travelBefore[h].Z) << "height " << kSampleHeights[h];
            }
        }
    };

    runRepro(0.1f);
    runRepro(10.0f);
}

TEST(SceneWindSystem, GlobalTravelPreservesThreeKnotLimitUnder64KnotEviction)
{
    ECS::World world;
    WindECS::SceneWindSystem system;

    // 8 m/s +X base + 0.5-weight additive V-shape (10 -> 0 -> 10 m/s over 0..500..1000 m) for 10 s:
    // 0 m -> 130 m, 250 m -> 105 m, 500 m (Left=80, Exact=40, Right=80), 750 m -> 105 m, 1000 m -> 130 m.
    const auto baseEntity = world.CreateEntity();
    world.AddComponentImmediate(baseEntity, WindToward(0.0f, 8.0f));
    auto overlay = WindToward(0.0f, 10.0f);
    overlay.BlendMode = Components::WindVolumeBlendMode::Additive;
    overlay.Priority = 1;
    overlay.Weight = 0.5f;
    overlay.Layers[0] = {500.0f, 0.0f, 0.0f};
    overlay.Layers[1] = {1000.0f, 0.0f, 10.0f};
    overlay.LayerCount = 2;
    const auto overlayEntity = world.CreateEntity();
    world.AddComponentImmediate(overlayEntity, overlay);

    system.Update(world, 0.0f);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }

    {
        const auto field = Engine::Renderer::WindField::Read(world);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(250.0f), {105.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(500.0f), {40.0, 0.0, 0.0}, 1.0e-3);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(750.0f), {105.0, 0.0, 0.0}, 1.0e-3);
    }

    // Remove the additive overlay, freeze 0..1000 m at zero wind, and step high-error zigzag knots
    // past the 64-knot cap (66 knots total) so EnforceKnotCap must evict from the 500 m {Left, Exact, Right} triple.
    world.DestroyEntityImmediate(overlayEntity);
    {
        auto* editable = world.GetComponentForWrite<Components::WindVolume>(baseEntity);
        editable->Speed = 0.0f;
        editable->Layers[0] = {1000.0f, 0.0f, 0.0f};
        editable->Layers[1] = {1500.0f, 0.0f, 200.0f};
        editable->LayerCount = 2;
        for (int frame = 0; frame < 4; ++frame)
        {
            AdvanceWindClock(0.25f);
            system.Update(world, 0.25f);
        }
    }
    for (int step = 1; step <= 30; ++step)
    {
        auto* editable = world.GetComponentForWrite<Components::WindVolume>(baseEntity);
        editable->Speed = 0.0f;
        editable->Layers[0] = {1000.0f, 0.0f, 0.0f};
        editable->Layers[1] = {2000.0f + static_cast<float32>(step) * 20.0f, 0.0f, 200.0f};
        editable->Layers[2] = {2010.0f + static_cast<float32>(step) * 20.0f, 0.0f, 0.0f};
        editable->LayerCount = 3;
        for (int frame = 0; frame < 4; ++frame)
        {
            AdvanceWindClock(0.25f);
            system.Update(world, 0.25f);
        }
    }

    const auto afterEviction = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(250.0f), {105.0, 0.0, 0.0}, 1.0e-3);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(500.0f), {80.0, 0.0, 0.0}, 1.0e-3);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(750.0f), {105.0, 0.0, 0.0}, 1.0e-3);
}

TEST(SceneWindSystem, GlobalTravelHandlesNaNHeightSafely)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    auto global = WindToward(0.0f, 8.0f);
    global.Layers[0] = {1000.0f, 0.0f, 16.0f};
    global.LayerCount = 1;
    world.AddComponentImmediate(world.CreateEntity(), global);

    system.Update(world, 0.0f);
    for (int frame = 0; frame < 40; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }

    const float32 nanHeight = std::numeric_limits<float32>::quiet_NaN();
    const auto field = Engine::Renderer::WindField::Read(world);
    ExpectVectorNear(field.SampleGlobalMeanAtHeight(nanHeight).Velocity, {8.0f, 0.0f, 0.0f}, 1.0e-4f);
    ExpectTravelNear(field.SampleGlobalTravelAtHeight(nanHeight), {80.0, 0.0, 0.0}, 1.0e-3);
}

TEST(SceneWindSystem, GlobalTravelCapEvictionHoldsErrorWithinMinimumChordBound)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    auto global = WindToward(0.0f, 0.0f);
    constexpr float32 kMinimumChordErrorMeters = 0.4f;
    global.Layers[0] = {500.0f, 0.0f, kMinimumChordErrorMeters};
    global.Layers[1] = {1000.0f, 0.0f, 0.0f};
    global.LayerCount = 2;
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, global);

    // Build a designated low-error peak (0.4 m chord error) at 500 m between 0 m and 1000 m.
    system.Update(world, 0.0f);
    for (int frame = 0; frame < 4; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }

    // Add 30 non-collinear zigzag peaks (60 more knots -> 63 total, still under the 64-knot cap),
    // each with >= 9.1 m chord error so 500 m remains the unique smallest-error inactive knot.
    for (int step = 0; step < 30; ++step)
    {
        auto* editable = world.GetComponentForWrite<Components::WindVolume>(entity);
        editable->Speed = 0.0f;
        editable->Layers[0] = {1000.0f + static_cast<float32>(step) * 100.0f, 0.0f, 0.0f};
        editable->Layers[1] = {1050.0f + static_cast<float32>(step) * 100.0f, 0.0f, 10.0f};
        editable->Layers[2] = {1100.0f + static_cast<float32>(step) * 100.0f, 0.0f, 0.0f};
        editable->LayerCount = 3;
        for (int frame = 0; frame < 4; ++frame)
        {
            AdvanceWindClock(0.25f);
            system.Update(world, 0.25f);
        }
    }

    const auto beforeEviction = Engine::Renderer::WindField::Read(world);
    ExpectTravelNear(beforeEviction.SampleGlobalTravelAtHeight(500.0f), {0.4, 0.0, 0.0}, 1.0e-5);
    ExpectTravelNear(beforeEviction.SampleGlobalTravelAtHeight(1050.0f), {10.0, 0.0, 0.0}, 1.0e-5);
    ExpectTravelNear(beforeEviction.SampleGlobalTravelAtHeight(2550.0f), {10.0, 0.0, 0.0}, 1.0e-5);
    ExpectTravelNear(beforeEviction.SampleGlobalTravelAtHeight(3950.0f), {10.0, 0.0, 0.0}, 1.0e-5);

    // Step 30 adds two knots (65 -> capped to 64), evicting only the 500 m knot within its 0.4 m bound.
    auto* editable = world.GetComponentForWrite<Components::WindVolume>(entity);
    editable->Speed = 0.0f;
    editable->Layers[0] = {4000.0f, 0.0f, 0.0f};
    editable->Layers[1] = {4050.0f, 0.0f, 10.0f};
    editable->Layers[2] = {4100.0f, 0.0f, 0.0f};
    editable->LayerCount = 3;
    for (int frame = 0; frame < 4; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }

    const auto afterEviction = Engine::Renderer::WindField::Read(world);
    const float64 evictedStep =
        (afterEviction.SampleGlobalTravelAtHeight(500.0f) - beforeEviction.SampleGlobalTravelAtHeight(500.0f)).Length();
    EXPECT_LE(evictedStep, static_cast<float64>(kMinimumChordErrorMeters) + 1.0e-4);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(500.0f), {0.0, 0.0, 0.0}, 1.0e-5);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(250.0f), {0.0, 0.0, 0.0}, 1.0e-5);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(1050.0f), {10.0, 0.0, 0.0}, 1.0e-5);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(2550.0f), {10.0, 0.0, 0.0}, 1.0e-5);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(3950.0f), {10.0, 0.0, 0.0}, 1.0e-5);
    ExpectTravelNear(afterEviction.SampleGlobalTravelAtHeight(4050.0f), {10.0, 0.0, 0.0}, 1.0e-5);
}

TEST(SceneWindSystem, GlobalTravelMergesTurningLayerLeftLimitAndMatchesSampleGlobalMean)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    // Two turning layers and an additive overlay: the height mean, the point mean and the travel agree at each height.
    auto base = WindToward(15.0f, 8.3f);
    base.Turbulence = 0.25f;
    base.Layers[0] = {1000.0f, 125.0f, 19.1f};
    base.Layers[1] = {2000.0f, 260.0f, 11.4f};
    base.LayerCount = 2;
    world.AddComponentImmediate(world.CreateEntity(), base);

    auto additive = WindToward(40.0f, 3.5f);
    additive.BlendMode = Components::WindVolumeBlendMode::Additive;
    additive.Priority = 1;
    additive.Weight = 0.6f;
    additive.Turbulence = 0.7f;
    additive.Layers[0] = {1000.0f, 210.0f, 7.2f};
    additive.LayerCount = 1;
    world.AddComponentImmediate(world.CreateEntity(), additive);

    system.Update(world, 0.0f);
    constexpr int kFrames = 400; // 100 s at 0.25 s/frame
    for (int frame = 0; frame < kFrames; ++frame)
    {
        AdvanceWindClock(0.25f);
        system.Update(world, 0.25f);
    }

    const auto field = Engine::Renderer::WindField::Read(world);
    // Multi-layer parity between SampleGlobalMeanAtHeight, SampleGlobalMean, and integrated travel.
    for (const float32 height : {0.0f, 400.0f, 1000.0f, 1500.0f, 2000.0f, 2500.0f})
    {
        const auto meanAtHeight = field.SampleGlobalMeanAtHeight(height);
        const auto meanAtPoint = field.SampleGlobalMean({0.0, static_cast<float64>(height), 0.0});
        ExpectVectorNear(meanAtHeight.Velocity, meanAtPoint.Velocity, 1.0e-5f);
        EXPECT_NEAR(meanAtHeight.Gustiness, meanAtPoint.Gustiness, 1.0e-5f);
        ExpectTravelNear(field.SampleGlobalTravelAtHeight(height),
                         Mathematics::Vector3F64(meanAtPoint.Velocity) * 100.0, 1.0e-3);
    }

    // Left limit at 1000 m equals the exact knot value even when float32 Lerp(a, b, 1.0f) != b
    // (100.0f + (0.1f - 100.0f) * 1.0f differs from 0.1f by ~1.53e-6 m/s).
    {
        ECS::World leftWorld;
        WindECS::SceneWindSystem leftSystem;
        auto steep = WindToward(0.0f, 100.0f);
        steep.Layers[0] = {1000.0f, 0.0f, 0.1f};
        steep.Layers[1] = {2000.0f, 90.0f, 15.0f};
        steep.LayerCount = 2;
        leftWorld.AddComponentImmediate(leftWorld.CreateEntity(), steep);

        leftSystem.Update(leftWorld, 0.0f);
        for (int frame = 0; frame < kFrames; ++frame)
        {
            AdvanceWindClock(0.25f);
            leftSystem.Update(leftWorld, 0.25f);
        }

        const auto leftField = Engine::Renderer::WindField::Read(leftWorld);
        const float32 justBelow = std::nextafter(1000.0f, 0.0f);
        const Mathematics::Vector3F64 travelAtKnot = leftField.SampleGlobalTravelAtHeight(1000.0f);
        const Mathematics::Vector3F64 travelJustBelow = leftField.SampleGlobalTravelAtHeight(justBelow);
        const Mathematics::Vector3F64 travelAtGround = leftField.SampleGlobalTravelAtHeight(0.0f);
        const float64 expectedDeltaX =
            (travelAtGround.X - travelAtKnot.X) * ((1000.0 - static_cast<float64>(justBelow)) / 1000.0);
        EXPECT_NEAR(travelJustBelow.X - travelAtKnot.X, expectedDeltaX, 1.0e-5);
    }
}
