// A terrain modifier on a planet takes its frame from its exact position and the planet's exact center. At an Earth
// radius a 32-bit offset moves in steps of 0.125 to 0.5 m per axis, so these tests move a flatten by 0.1 m along the
// surface and read where its baked footprint goes and how high it levels.

#include <gtest/gtest.h>

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainTestHelpers.h"

#include <cmath>
#include <initializer_list>
#include <utility>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;
using Mathematics::Vector3F64;
using Mathematics::WorldPosition;

constexpr float64 kEarthRadius = 6371000.0;
// The flatten levels to its entity, this high above the nominal ground.
constexpr float64 kPadHeight = 10.3;
constexpr float32 kPadRadius = 60.0f;
constexpr float32 kPadFalloff = 60.0f;
// The probe grid: tangent meters to each side of the pad's center, and the spacing.
constexpr float64 kProbeHalfExtent = 130.0;
constexpr float64 kProbeStep = 2.0;
constexpr float64 kMove = 0.1;

struct ScopedTerrainService
{
    ScopedTerrainService()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }
    ~ScopedTerrainService()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
    }
};

// The test's own frame about a unit direction, built in double: the oracle the readings are taken in.
struct ProbeFrame
{
    Vector3F64 Up;
    Vector3F64 X;
    Vector3F64 Z;
};

ProbeFrame MakeProbeFrame(const Vector3F64& up)
{
    const Vector3F64 x = Vector3F64::Cross(up, Vector3F64{0.0, 0.0, 1.0}).Normalize();
    return {up, x, Vector3F64::Cross(up, x)};
}

// The pad's centroid along X and Z of `frame`, in tangent meters, and its height at frame.Up.
struct PadReading
{
    float64 CentroidX = 0.0;
    float64 CentroidZ = 0.0;
    float32 CenterHeight = 0.0f;
};

PadReading ReadPad(const TerrainService& service, ECS::EntityHandle planet, const ProbeFrame& frame, float64 radius)
{
    float64 sum = 0.0, sumX = 0.0, sumZ = 0.0;
    for (float64 z = -kProbeHalfExtent; z <= kProbeHalfExtent; z += kProbeStep)
        for (float64 x = -kProbeHalfExtent; x <= kProbeHalfExtent; x += kProbeStep)
        {
            const Vector3F64 direction = (frame.Up * radius + frame.X * x + frame.Z * z).Normalize();
            const float64 height =
                TerrainTests::PlanetLayerHeight(service, planet, static_cast<Mathematics::Vector3>(direction));
            sum += height;
            sumX += height * x;
            sumZ += height * z;
        }
    PadReading reading;
    if (sum > 0.0)
    {
        reading.CentroidX = sumX / sum;
        reading.CentroidZ = sumZ / sum;
    }
    reading.CenterHeight = TerrainTests::PlanetLayerHeight(service, planet, static_cast<Mathematics::Vector3>(frame.Up));
    return reading;
}

// A planet of `radius` with no relief whose entity stands at `center`, so a pad's height is the layer's.
ECS::EntityHandle CreateBarePlanet(ECS::World& world, float64 radius, const WorldPosition& center)
{
    const ECS::EntityHandle planet = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = static_cast<float32>(radius);
    world.AddComponentImmediate<Components::Terrain>(planet, terrain);
    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = 0.0f;
    world.AddComponentImmediate<Components::TerrainPlanetRelief>(planet, relief);
    Components::WorldTransform transform{};
    transform.Position = center;
    world.AddComponentImmediate<Components::WorldTransform>(planet, transform);
    return planet;
}

// A circle flatten whose entity stands at `position`, leveling to its own distance from the planet's center.
ECS::EntityHandle CreateFlattenPad(ECS::World& world, const WorldPosition& position)
{
    const ECS::EntityHandle pad = world.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Circle;
    volume.Radius = kPadRadius;
    volume.Falloff = kPadFalloff;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(pad, volume);
    Components::TerrainFlattenEffect flatten{};
    flatten.UseVolumeHeight = true;
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(pad, flatten);
    Components::WorldTransform transform{};
    transform.Position = position;
    world.AddComponentImmediate<Components::WorldTransform>(pad, transform);
    return pad;
}

void Tick(ECS::World& world, TerrainModifierSystem& system)
{
    system.Update(world, 1.0f / 60.0f);
    world.SwapLifecycleEvents();
}

// One planet of `radius` at `center` with a pad kPadHeight above its ground at direction `up`.
struct PadScene
{
    ScopedTerrainService TerrainScope;
    ECS::World World;
    TerrainModifierSystem System;
    ECS::EntityHandle Planet;
    ECS::EntityHandle Pad;

    PadScene(float64 radius, const WorldPosition& center, const WorldPosition& padPosition)
    {
        EnableTerrainModifierLifecycleEvents(World);
        Planet = CreateBarePlanet(World, radius, center);
        Pad = CreateFlattenPad(World, padPosition);
        for (int i = 0; i < 4; ++i)
            Tick(World, System);
    }
};

// The direction (1, 2, 3) from the center: no component is small, so each one takes a 32-bit step of 0.125 m or more
// at an Earth radius.
Vector3F64 PadDirection()
{
    return Vector3F64{1.0, 2.0, 3.0}.Normalize();
}

// The bound a 32-bit offset breaks: 1 mm at 2 km (its error there is about 0.1 mm), 1 cm farther out.
float64 BoundAt(float64 radius)
{
    return radius < 10000.0 ? 1.0e-3 : 1.0e-2;
}

} // namespace

// A pad moved 0.1 m along the surface moves its baked footprint by 0.1 m and levels where its entity stands, on a
// 2 km and a 600 km planet at the origin and on an Earth-radius planet far from it. The second bake is a region bake,
// so the old and the new footprint of the move are the dirty caps.
TEST(TerrainModifierPlanetFrame, APadMovedUnderOneStepMovesItsFootprintByTheMove)
{
    const WorldPosition farCenter{2.0e7, 1.6e7, -1.2e7};
    for (const auto& [radius, center] : {std::pair{2000.0, WorldPosition{}}, std::pair{600000.0, WorldPosition{}},
                                         std::pair{kEarthRadius, farCenter}})
    {
        const ProbeFrame frame = MakeProbeFrame(PadDirection());
        PadScene scene(radius, center, center + frame.Up * (radius + kPadHeight));
        const PadReading before = ReadPad(TerrainService::Get(), scene.Planet, frame, radius);

        auto* transform = scene.World.GetComponentForWrite<Components::WorldTransform>(scene.Pad);
        ASSERT_NE(transform, nullptr);
        transform->Position = transform->Position + frame.X * kMove;
        Tick(scene.World, scene.System);
        const PadReading after = ReadPad(TerrainService::Get(), scene.Planet, frame, radius);

        const float64 bound = BoundAt(radius);
        EXPECT_NEAR(before.CenterHeight, kPadHeight, bound) << "radius " << radius << " m: the pad levels elsewhere";
        EXPECT_NEAR(before.CentroidX, 0.0, bound) << "radius " << radius << " m: the pad is off its entity";
        EXPECT_NEAR(before.CentroidZ, 0.0, bound) << "radius " << radius << " m: the pad is off its entity";
        EXPECT_NEAR(after.CentroidX - before.CentroidX, kMove, bound)
            << "radius " << radius << " m: a move of " << kMove << " m moved the footprint by "
            << after.CentroidX - before.CentroidX << " m";
        EXPECT_NEAR(after.CentroidZ - before.CentroidZ, 0.0, bound) << "radius " << radius << " m";
    }
}

// Two Earth-radius planets far from the origin whose centers share one 32-bit value, 0.1 m apart along the surface,
// and one pad at one world position: each planet bakes the pad about its own exact center, 0.1 m apart.
TEST(TerrainModifierPlanetFrame, TwoCentersThatShareOne32BitValueBakeThePadAboutEachExactCenter)
{
    const ProbeFrame frame = MakeProbeFrame(PadDirection());
    const WorldPosition first{2.0e7, 1.6e7, -1.2e7};
    const WorldPosition second = first + frame.X * kMove;
    const Mathematics::Vector3 first32 = first - WorldPosition{};
    const Mathematics::Vector3 second32 = second - WorldPosition{};
    ASSERT_TRUE(first32.x == second32.x && first32.y == second32.y && first32.z == second32.z)
        << "the two centers must share one 32-bit value";
    const WorldPosition padPosition = first + frame.Up * (kEarthRadius + kPadHeight);

    PadReading aboutFirst;
    {
        PadScene scene(kEarthRadius, first, padPosition);
        aboutFirst = ReadPad(TerrainService::Get(), scene.Planet, frame, kEarthRadius);
    }
    PadScene scene(kEarthRadius, second, padPosition);
    const PadReading aboutSecond = ReadPad(TerrainService::Get(), scene.Planet, frame, kEarthRadius);

    ASSERT_GT(aboutFirst.CenterHeight, 1.0f) << "the pad baked nothing on the first planet";
    EXPECT_NEAR(aboutSecond.CentroidX - aboutFirst.CentroidX, -kMove, 1.0e-2)
        << "the pad sits " << aboutSecond.CentroidX - aboutFirst.CentroidX << " m from where it sits on the first planet";
    EXPECT_NEAR(aboutSecond.CentroidZ - aboutFirst.CentroidZ, 0.0, 1.0e-2);
}
