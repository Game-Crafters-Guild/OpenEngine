// SceneWindSystem: the gather of the scene's SceneWind and planet into the frame's wind query, the check
// of out-of-range values against the one range of each value, and the gusts that move with the air and do
// not jump when the wind turns.

#include "Components/SceneWind.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Time.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "WindECS/Systems/SceneWindSystem.h"

#include <gtest/gtest.h>

#include <cmath>
#include <numbers>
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

Components::SceneWind WindToward(float blowsToward, float speed)
{
    Components::SceneWind wind;
    wind.BlowsToward = blowsToward;
    wind.Speed = speed;
    return wind;
}

// The factor of the wind now over the steady wind at each of a row of ground points.
std::vector<float> GustFactors(const ECS::World& world)
{
    const Wind::WindQuery query = WindECS::SceneWindQuery(world);
    std::vector<float> factors;
    for (int index = 0; index < 32; ++index)
    {
        const Mathematics::WorldPosition point{index * 13.0, 1.0, index * -7.0};
        factors.push_back(query.SampleNow(point).Length() / query.SampleMean(point).Velocity.Length());
    }
    return factors;
}

} // namespace

TEST(SceneWindSystem, TheQueryIsTheFirstSceneWindOrTheDefault)
{
    ECS::World world;
    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    ExpectVectorNear(WindECS::SceneWindQuery(world).SampleMean({}).Velocity,
                     {8.0f * std::cos(std::numbers::pi_v<float> / 6.0f), 0.0f, 8.0f * std::sin(std::numbers::pi_v<float> / 6.0f)},
                     1.0e-5f);

    const ECS::EntityHandle first = world.CreateEntity();
    const ECS::EntityHandle second = world.CreateEntity();
    world.AddComponentImmediate(second, WindToward(0.0f, 3.0f));
    world.AddComponentImmediate(first, WindToward(90.0f, 12.0f));
    system.Update(world, 0.0f);
    ExpectVectorNear(WindECS::SceneWindQuery(world).SampleMean({}).Velocity, {0.0f, 0.0f, 12.0f}, 1.0e-5f);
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
    const Wind::WindQuery query = WindECS::SceneWindQuery(world);
    EXPECT_TRUE(query.Frame().IsPlanet());
    ExpectVectorNear(query.SampleMean({3000.0, -3000.0, 0.0}).Velocity, {0.0f, 5.0f, 0.0f}, 1.0e-4f);
}

TEST(SceneWindSystem, AValueOutOfRangeIsReplacedByTheNearestValidOne)
{
    ECS::World world;
    Components::SceneWind wind = WindToward(450.0f, 250.0f);
    wind.Gustiness = 2.0f;
    wind.GustSize = 0.0f;
    wind.LayerCount = 9;
    wind.Layers[0].BlowsToward = -90.0f;
    world.AddComponentImmediate(world.CreateEntity(), wind);

    WindECS::SceneWindSystem system;
    system.Update(world, 0.0f);
    const Wind::WindQuery query = WindECS::SceneWindQuery(world);
    const Wind::WindSettings& settings = query.Settings();
    EXPECT_EQ(settings.BlowsTowardDegrees, 90.0f) << "a direction wraps";
    EXPECT_EQ(settings.SpeedMetersPerSecond, Components::kSceneWindMaxSpeed);
    EXPECT_EQ(settings.Gustiness, 1.0f);
    EXPECT_EQ(settings.GustSizeMeters, Components::kSceneWindMinGustSize);
    EXPECT_EQ(settings.LayerCount, Wind::kMaxWindLayers);
    EXPECT_EQ(settings.Layers[0].BlowsTowardDegrees, 270.0f) << "a negative direction wraps up";
}

// Each value has one range: the Inspector's slider bounds (the reflected @ge-range) are the bounds the
// system applies, and a direction has none.
TEST(SceneWindSystem, TheInspectorRangesAreTheRangesTheSystemApplies)
{
    struct ExpectedRange
    {
        ECS::ComponentTypeId Type;
        const char* Field;
        float Min;
        float Max;
    };
    const ECS::ComponentTypeId sceneWind = ECS::GetComponentTypeId<Components::SceneWind>();
    const ECS::ComponentTypeId layer = ECS::GetComponentTypeId<Components::SceneWindLayer>();
    const ExpectedRange ranges[] = {
        {sceneWind, "Speed", 0.0f, Components::kSceneWindMaxSpeed},
        {sceneWind, "Gustiness", 0.0f, 1.0f},
        {sceneWind, "GustSize", Components::kSceneWindMinGustSize, Components::kSceneWindMaxGustSize},
        {sceneWind, "LayerCount", 0.0f, static_cast<float>(Components::kMaxSceneWindLayers)},
        {layer, "Speed", 0.0f, Components::kSceneWindMaxSpeed},
    };
    for (const ExpectedRange& range : ranges)
    {
        const ECS::FieldInfo* field = ECS::ComponentFieldRegistry::FindField(range.Type, range.Field);
        ASSERT_NE(field, nullptr) << range.Field;
        EXPECT_TRUE(field->HasRange) << range.Field;
        EXPECT_EQ(field->MinValue, range.Min) << range.Field;
        EXPECT_EQ(field->MaxValue, range.Max) << range.Field;
    }
    for (const ECS::ComponentTypeId type : {sceneWind, layer})
    {
        const ECS::FieldInfo* direction = ECS::ComponentFieldRegistry::FindField(type, "BlowsToward");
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
        Time::Detail::SetFrameDeltaTime(0.25f);
        system.Update(world, 0.25f);
    }
    const std::vector<float> beforeTurn = GustFactors(world);
    EXPECT_NE(start, beforeTurn) << "the gusts move with the air";

    world.GetComponentForWrite<Components::SceneWind>(entity)->BlowsToward = 180.0f;
    Time::Detail::SetFrameDeltaTime(1.0f / 60.0f);
    system.Update(world, 1.0f / 60.0f);
    const std::vector<float> afterTurn = GustFactors(world);
    for (size_t index = 0; index < beforeTurn.size(); ++index)
        EXPECT_NEAR(afterTurn[index], beforeTurn[index], 0.01f) << "point " << index;
}
