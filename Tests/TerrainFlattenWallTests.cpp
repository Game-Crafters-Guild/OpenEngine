// The flatten walls (TerrainECS/FlattenWall/FlattenWall.h): a flatten volume whose target is far from the ground under
// it reports the steepest wall that it makes, with the numbers and the fix that the Inspector shows. The modifier
// system measures it from the composed ground before the volume and after it.

#include <gtest/gtest.h>

#include "EngineLogCapture.h"
#include "TerrainModifierSystemTestAccess.h"
#include "TerrainTestHelpers.h"

#include "Components/Name.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierBlend.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/FlattenWall/FlattenWall.h"
#include "TerrainECS/TerrainHeightFunction/ITerrainHeightFunction.h"
#include "TerrainECS/TerrainHeightFunction/RevocableTerrainHeightFunction.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;
using Components::TerrainModifierBlend;

constexpr float32 kTerrainSize = 1024.0f;
constexpr float32 kHeightScale = 64.0f;
// A corridor runs along Z through the middle of the terrain, from z 200 m to z 800 m.
constexpr float32 kCorridorX = 512.0f;
constexpr float32 kCorridorStartZ = 200.0f;
constexpr float32 kCorridorEndZ = 800.0f;
// The river bed of the fixture that showed the walls: 4.5 m wide on each side with a 9 m falloff.
constexpr float32 kBedRadius = 4.5f;
constexpr float32 kBedFalloff = 9.0f;

float32 Degrees(float32 radians)
{
    return radians * 180.0f / std::numbers::pi_v<float32>;
}

float32 LimitSlope()
{
    return std::tan(kFlattenWallSlopeLimitDegrees * std::numbers::pi_v<float32> / 180.0f);
}

// The slope across one meter at the middle of a falloff ramp of `falloff` meters that moves the ground `drop` meters:
// the change of the shape's own weight (ShapeFalloffWeight) between the two sides of the middle.
float32 MiddleOfRampSlope(float32 drop, float32 falloff)
{
    const float32 middle = -0.5f * falloff;
    return drop * (ShapeFalloffWeight(middle + 0.5f, falloff, 0.0f) - ShapeFalloffWeight(middle - 0.5f, falloff, 0.0f));
}

Components::TerrainFlattenEffect Flatten(TerrainModifierBlend blend, float32 targetHeight, bool relativeToVolume = true)
{
    Components::TerrainFlattenEffect flatten{};
    flatten.Blend = blend;
    flatten.TargetHeight = targetHeight;
    flatten.UseVolumeHeight = relativeToVolume;
    return flatten;
}

// The terrain and spline services, made first and shut down last.
struct ScopedServices
{
    ScopedServices()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        if (SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Shutdown();
        SplineECS::SplineService::Initialize();
    }
    ~ScopedServices()
    {
        SplineECS::SplineService::Shutdown();
        TerrainService::Shutdown();
    }
};

// Where a corridor runs: along Z at `X`, from `StartZ` to `EndZ`.
struct CorridorPlace
{
    float32 X = kCorridorX;
    float32 StartZ = kCorridorStartZ;
    float32 EndZ = kCorridorEndZ;
};

// Who runs the scene: the Editor measures the walls (SetFlattenWallsMeasured), a game does not.
enum class SceneHost
{
    Editor,
    Game
};

// Ground that climbs `slope` meters a meter east of `startX` (terrain-local meters), and is flat west of it.
class GroundRisingEast final : public ITerrainHeightFunction
{
public:
    GroundRisingEast(float32 startX, float32 slope)
        : m_StartX(startX)
        , m_Slope(slope)
    {
    }
    void HeightRow(float32, std::span<const float32> x, float32, std::span<float32> outMeters) const override
    {
        for (std::size_t index = 0; index < x.size(); ++index)
            outMeters[index] = HeightAt(x[index]);
    }
    TerrainHeightRange HeightRange(float32 minX, float32, float32 maxX, float32, float32) const override
    {
        return {HeightAt(minX), HeightAt(maxX)};
    }

private:
    float32 HeightAt(float32 x) const { return m_Slope * std::max(0.0f, x - m_StartX); }

    float32 m_StartX = 0.0f;
    float32 m_Slope = 0.0f;
};

// A tiled terrain of 1024 m at 1 sample a meter, whose corner is at the origin: flat, or on the base `ground`.
class FlattenWallScene
{
public:
    explicit FlattenWallScene(SceneHost host = SceneHost::Editor, std::unique_ptr<ITerrainHeightFunction> ground = {})
    {
        // A game never calls the switch: its default is what the Player gets.
        if (host == SceneHost::Editor)
            m_System.SetFlattenWallsMeasured(true);
        if (ground)
            m_Ground = std::make_shared<RevocableTerrainHeightFunction>(std::move(ground));
        EnableTerrainModifierLifecycleEvents(World);
        m_Handle = MakeTerrainSet();
        Components::Terrain terrain = TerrainOf(m_Handle);
        m_Terrain = World.CreateEntity();
        World.AddComponentImmediate<Components::Terrain>(m_Terrain, terrain);
        World.AddComponentImmediate<Components::WorldTransform>(
            m_Terrain, TerrainTests::TransformOfATerrainWithItsCornerAt(m_Handle, terrain));
    }

    // A straight spline corridor along Z at height `splineY`, `radius` wide on each side, carrying `flatten`.
    ECS::EntityHandle AddCorridor(float32 splineY, float32 radius, float32 falloff,
                                  const Components::TerrainFlattenEffect& flatten, float32 priority = 0.0f,
                                  CorridorPlace place = {})
    {
        auto& splines = SplineECS::SplineService::Get();
        const SplineECS::SplineHandle handle = splines.CreateSpline(Spline::SplineType::CatmullRom, false);
        Spline::SplineData* data = splines.GetSplineData(handle);
        for (const float32 z : {place.StartZ, 0.5f * (place.StartZ + place.EndZ), place.EndZ})
            data->AddPoint(Mathematics::Vector3(place.X, splineY, z), radius);
        splines.RebuildCache(handle);

        const ECS::EntityHandle volume = World.CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        World.AddComponentImmediate<Components::SplineComponent>(volume, spline);
        Components::TerrainModifierVolume shape{};
        shape.Shape = Components::TerrainVolumeShape::SplinePath;
        shape.Falloff = falloff;
        shape.Priority = priority;
        World.AddComponentImmediate<Components::TerrainModifierVolume>(volume, shape);
        World.AddComponentImmediate<Components::TerrainFlattenEffect>(volume, flatten);
        World.AddComponentImmediate<Components::WorldTransform>(volume, Components::WorldTransform{});
        return volume;
    }

    // A rectangle of `halfX` by `halfZ` meters at (x, z) that sets the ground to the world height `groundY` ahead of
    // every corridor, with a hard edge or a flank `falloff` meters wide: a block of ground under part of a corridor,
    // or a hill beside one.
    ECS::EntityHandle AddBlock(float32 x, float32 z, float32 halfX, float32 halfZ, float32 groundY,
                               float32 falloff = 0.0f)
    {
        const ECS::EntityHandle volume = World.CreateEntity();
        Components::TerrainModifierVolume shape{};
        shape.Shape = Components::TerrainVolumeShape::Rectangle;
        shape.RectHalfX = halfX;
        shape.RectHalfZ = halfZ;
        shape.Falloff = falloff;
        shape.Priority = -1.0f;
        World.AddComponentImmediate<Components::TerrainModifierVolume>(volume, shape);
        World.AddComponentImmediate<Components::TerrainFlattenEffect>(
            volume, Flatten(TerrainModifierBlend::Set, groundY, /*relativeToVolume*/ false));
        Components::WorldTransform transform{};
        transform.Position.X = x;
        transform.Position.Z = z;
        World.AddComponentImmediate<Components::WorldTransform>(volume, transform);
        return volume;
    }

    void MoveTerrainY(float32 y)
    {
        World.GetComponentForWrite<Components::WorldTransform>(m_Terrain)->Position.Y = y;
    }

    void SetFalloff(ECS::EntityHandle volume, float32 falloff)
    {
        World.GetComponentForWrite<Components::TerrainModifierVolume>(volume)->Falloff = falloff;
    }

    void SetName(ECS::EntityHandle entity, const char* name)
    {
        World.AddComponentImmediate<Components::Name>(entity, Components::MakeName(name));
    }

    // Destroys the terrain's set and makes a new one in its place, as a change of the terrain's size does.
    void MakeTerrainSetAgain()
    {
        TerrainService::Get().DestroyTiledTerrain(m_Handle);
        m_Handle = MakeTerrainSet();
        Components::Terrain* terrain = World.GetComponentForWrite<Components::Terrain>(m_Terrain);
        terrain->TiledTerrainHandle = m_Handle.Index;
        terrain->TiledTerrainGeneration = m_Handle.Generation;
    }

    // A second terrain of the scene with a set of its own, which holds no wall until one is stored.
    TiledTerrainData& AddTerrainSet()
    {
        const TiledTerrainHandle handle = MakeTerrainSet();
        World.AddComponentImmediate<Components::Terrain>(World.CreateEntity(), TerrainOf(handle));
        return *TerrainService::Get().GetTiledTerrainData(handle);
    }

    // The volume's wall after the modifier system took the scene's edits.
    std::optional<FlattenWall> WallOf(ECS::EntityHandle volume)
    {
        for (int update = 0; update < 3; ++update)
        {
            World.SwapLifecycleEvents();
            m_System.Update(World, 1.0f / 60.0f);
        }
        return FindFlattenWall(World, volume);
    }

    // Waits for the measures that a job pool runs; the next WallOf takes them.
    void WaitForMeasures() { m_System.WaitForFlattenWallsForTests(); }

    FlattenWallScene(const FlattenWallScene&) = delete;
    FlattenWallScene& operator=(const FlattenWallScene&) = delete;

private:
    ScopedServices m_Services;

public:
    ECS::World World;

private:
    std::shared_ptr<const RevocableTerrainHeightFunction> m_Ground;
    TiledTerrainHandle m_Handle{};
    ECS::EntityHandle m_Terrain{};
    TerrainModifierSystem m_System;

    TiledTerrainHandle MakeTerrainSet() const
    {
        TiledTerrainConfig config{};
        config.WorldSizeX = kTerrainSize;
        config.WorldSizeZ = kTerrainSize;
        config.HeightScale = kHeightScale;
        config.SamplesPerMeter = 1.0f;
        if (m_Ground)
        {
            config.Base.Source = Components::TerrainBaseSource::Function;
            config.Base.HeightFunction = m_Ground;
        }
        const TiledTerrainHandle handle = TerrainService::Get().CreateTiledTerrain(config);
        TerrainTests::PlaceTiledTerrainCorner(*TerrainService::Get().GetTiledTerrainData(handle), 0.0, 0.0);
        return handle;
    }

    Components::Terrain TerrainOf(TiledTerrainHandle handle) const
    {
        Components::Terrain terrain{};
        if (m_Ground)
            terrain.BaseSource = Components::TerrainBaseSource::Function;
        terrain.SizeX = kTerrainSize;
        terrain.SizeZ = kTerrainSize;
        terrain.HeightScale = kHeightScale;
        terrain.TiledTerrainHandle = handle.Index;
        terrain.TiledTerrainGeneration = handle.Generation;
        return terrain;
    }
};

} // namespace

// A river bed whose spline lies on the ground and cuts 2 m deep makes a gentle bank: no wall.
TEST(TerrainFlattenWall, AShallowBedOnTheGroundMakesNoWall)
{
    FlattenWallScene scene;
    const ECS::EntityHandle bed = scene.AddCorridor(0.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, -2.0f));
    EXPECT_FALSE(scene.WallOf(bed).has_value());
}

// The fixture's case: a bed authored at 34 m on ground at 380 m cuts 346 m deep with a 9 m falloff. The wall is the
// slope across one sample at the middle of the ramp, and the Falloff that brings it to the limit is the one whose
// ramp peak (1.5 times its mean slope) meets the limit.
TEST(TerrainFlattenWall, ADeepCutWithAShortFalloffReportsItsWallAndTheFix)
{
    FlattenWallScene scene;
    scene.MoveTerrainY(380.0f);
    const ECS::EntityHandle bed = scene.AddCorridor(34.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f));
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value()) << "a 346 m cut with a 9 m falloff reports no wall";
    EXPECT_EQ(wall->Volume, bed);
    EXPECT_TRUE(wall->Cut);
    EXPECT_TRUE(wall->SplineShape);
    EXPECT_TRUE(wall->RelativeToVolume);
    EXPECT_NEAR(wall->DropMeters, 346.0f, 0.01f);
    EXPECT_FLOAT_EQ(wall->RampMeters, kBedFalloff);
    EXPECT_NEAR(wall->GroundMeters, 380.0f, 0.01f);
    EXPECT_NEAR(wall->SlopeDegrees, Degrees(std::atan(MiddleOfRampSlope(346.0f, kBedFalloff))), 0.05f);
    EXPECT_FLOAT_EQ(wall->FalloffNeededMeters, std::ceil(1.5f * 346.0f / LimitSlope()));
    EXPECT_EQ(DescribeFlattenWall(*wall),
              "Set Falloff to 243 m to remove this wall. This corridor cuts 346 m below the ground with a 9 m falloff, "
              "which makes a wall of 89 degrees that the terrain cannot draw cleanly. Or put the spline's points on the "
              "ground and set Height Offset to the depth that you want (for example -3 m).");
}

// A corridor authored 200 m above the ground that fills up to its spline raises a wall as steep.
TEST(TerrainFlattenWall, AFillFarAboveTheGroundReportsARaisedWall)
{
    FlattenWallScene scene;
    const ECS::EntityHandle dike = scene.AddCorridor(200.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Max, 0.0f));
    const std::optional<FlattenWall> wall = scene.WallOf(dike);
    ASSERT_TRUE(wall.has_value());
    EXPECT_FALSE(wall->Cut);
    EXPECT_NEAR(wall->DropMeters, 200.0f, 0.01f);
    EXPECT_NE(DescribeFlattenWall(*wall).find("This corridor raises the ground 200 m with a 9 m falloff"), std::string::npos)
        << DescribeFlattenWall(*wall);
}

// With Relative To Volume off the target is a world height: the spline's own height does not matter, and the fix names
// Target Height and the ground's height there.
TEST(TerrainFlattenWall, AnAbsoluteTargetFarBelowTheGroundReportsTheGroundHeight)
{
    FlattenWallScene scene;
    scene.MoveTerrainY(120.0f);
    const ECS::EntityHandle cut =
        scene.AddCorridor(120.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Set, -30.0f, false));
    const std::optional<FlattenWall> wall = scene.WallOf(cut);
    ASSERT_TRUE(wall.has_value());
    EXPECT_FALSE(wall->RelativeToVolume);
    EXPECT_TRUE(wall->Cut);
    EXPECT_NEAR(wall->DropMeters, 150.0f, 0.01f);
    EXPECT_NE(DescribeFlattenWall(*wall).find("Or set Target Height closer to the ground, which is at 120 m here"),
              std::string::npos)
        << DescribeFlattenWall(*wall);
}

// A corridor at 2 m on ground at 0 m cuts nothing. Moving the terrain up 300 m leaves the corridor at its world height,
// so the same corridor now cuts 298 m: the edit of the terrain measures the wall again.
TEST(TerrainFlattenWall, MovingTheTerrainUpUnderACorridorMakesItsWall)
{
    FlattenWallScene scene;
    const ECS::EntityHandle bed = scene.AddCorridor(2.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f));
    ASSERT_FALSE(scene.WallOf(bed).has_value());

    scene.MoveTerrainY(300.0f);
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value()) << "the terrain's move did not measure the wall again";
    EXPECT_NEAR(wall->DropMeters, 298.0f, 0.01f);
}

// The ground a volume meets is the ground that the volumes ahead of it leave: a wide valley cuts the 380 m ground
// down to 36 m with a 400 m falloff and makes no wall, and the bed inside it cuts from the valley floor to -100 m.
TEST(TerrainFlattenWall, ABedInsideAValleyIsMeasuredFromTheValleyFloor)
{
    FlattenWallScene scene;
    scene.MoveTerrainY(380.0f);
    const ECS::EntityHandle valley =
        scene.AddCorridor(36.0f, 40.0f, 400.0f, Flatten(TerrainModifierBlend::Min, 0.0f), /*priority*/ 0.0f);
    const ECS::EntityHandle bed =
        scene.AddCorridor(-100.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f), /*priority*/ 1.0f);
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value());
    EXPECT_NEAR(wall->GroundMeters, 36.0f, 0.01f) << "the bed was measured on the ground under the valley";
    EXPECT_NEAR(wall->DropMeters, 136.0f, 0.01f);
    EXPECT_FALSE(scene.WallOf(valley).has_value());
}

// The steepest wall of a volume is not always the one that needs the widest Falloff. The wall that the Editor shows
// for a volume is the one that needs the widest Falloff, so its fix covers every place; at one Falloff, the steeper.
TEST(TerrainFlattenWall, TheWorstWallIsTheOneThatNeedsTheWidestFalloff)
{
    FlattenWallScene scene;
    FlattenWall steep;
    steep.Volume = scene.World.CreateEntity();
    steep.SlopeDegrees = 89.8f;
    steep.FalloffNeededMeters = 490.0f;
    FlattenWall wide = steep;
    wide.SlopeDegrees = 89.7f;
    wide.FalloffNeededMeters = 539.0f;
    TerrainModifierSystemTestAccess::StoreFlattenWalls(scene.AddTerrainSet(), {steep});
    TiledTerrainData& other = scene.AddTerrainSet();
    TerrainModifierSystemTestAccess::StoreFlattenWalls(other, {wide});
    ASSERT_TRUE(FindFlattenWall(scene.World, steep.Volume).has_value());
    EXPECT_FLOAT_EQ(FindFlattenWall(scene.World, steep.Volume)->FalloffNeededMeters, 539.0f);
    wide.FalloffNeededMeters = steep.FalloffNeededMeters;
    TerrainModifierSystemTestAccess::StoreFlattenWalls(other, {wide});
    EXPECT_FLOAT_EQ(FindFlattenWall(scene.World, steep.Volume)->SlopeDegrees, 89.8f)
        << "at the same Falloff the steeper wall is worse";
}

// A long corridor takes a station at most 16 m apart, so a wall under any 16 m of it is found: here a 17 m block of
// ground at 300 m under an 800 m corridor at 0 m, between two of the places that 32 stations spread over it would take
// (25.8 m apart, at z 409.7 m and 435.5 m).
TEST(TerrainFlattenWall, AWallUnderSixteenMetersOfALongCorridorIsFound)
{
    FlattenWallScene scene;
    const ECS::EntityHandle bed = scene.AddCorridor(0.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f),
                                                    0.0f, {.StartZ = 100.0f, .EndZ = 900.0f});
    scene.AddBlock(kCorridorX, 422.6f, 40.0f, 8.5f, 300.0f);
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value()) << "no station of the corridor is on the block";
    EXPECT_NEAR(wall->DropMeters, 300.0f, 0.01f);
}

// The Falloff that the notice names removes the wall, and 2 m less does not: on flat ground, where the ramp's peak
// gives it at once, and on the flank of a valley, where a wider ramp reaches higher ground.
TEST(TerrainFlattenWall, TheNamedFalloffRemovesTheWallOnFlatGround)
{
    FlattenWallScene scene;
    scene.MoveTerrainY(380.0f);
    const ECS::EntityHandle bed = scene.AddCorridor(34.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f));
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value());
    EXPECT_TRUE(wall->FalloffClears);
    const float32 named = wall->FalloffNeededMeters;
    scene.SetFalloff(bed, named);
    EXPECT_FALSE(scene.WallOf(bed).has_value()) << "Falloff " << named << " m leaves a wall";
    scene.SetFalloff(bed, named - 2.0f);
    EXPECT_TRUE(scene.WallOf(bed).has_value()) << "Falloff " << named - 2.0f << " m removes the wall too";
}

TEST(TerrainFlattenWall, TheNamedFalloffRemovesTheWallOnRisingGround)
{
    FlattenWallScene scene;
    scene.MoveTerrainY(380.0f);
    // A valley floor at 36 m, 80 m wide, whose flank climbs to the 380 m ground over 400 m on each side.
    scene.AddCorridor(36.0f, 40.0f, 400.0f, Flatten(TerrainModifierBlend::Min, 0.0f), /*priority*/ 0.0f);
    // A bed at 0 m on the flank, 100 m out from the floor, where the ground is near 90 m and climbs about 1 m a meter.
    const ECS::EntityHandle bed = scene.AddCorridor(0.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f),
                                                    /*priority*/ 1.0f, {.X = kCorridorX + 140.0f});
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value());
    EXPECT_TRUE(wall->FalloffClears);
    const float32 named = wall->FalloffNeededMeters;
    scene.SetFalloff(bed, named);
    EXPECT_FALSE(scene.WallOf(bed).has_value()) << "Falloff " << named << " m leaves a wall";
    scene.SetFalloff(bed, named - 2.0f);
    EXPECT_TRUE(scene.WallOf(bed).has_value()) << "Falloff " << named - 2.0f << " m removes the wall too";
}

// Beside a hill with a steep 30 m flank the Falloffs that clear do not form one run: 169 m clears, 180 to 210 m
// make walls again where the ramp climbs the flank, and 211 m clears. One meter short of 169 m, the notice names
// 169 m, not 211 m, so the number does not jump when the author is a little short.
TEST(TerrainFlattenWall, AFalloffJustShortOfAClearingOneNamesThatOne)
{
    FlattenWallScene scene;
    scene.AddBlock(kCorridorX + kBedRadius + 290.0f, 500.0f, 200.0f, 400.0f, 300.0f, /*falloff*/ 30.0f);
    const ECS::EntityHandle bed =
        scene.AddCorridor(-0.4f, kBedRadius, 168.0f, Flatten(TerrainModifierBlend::Min, 0.0f));
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value()) << "168 m makes no wall";
    ASSERT_TRUE(wall->FalloffClears);
    EXPECT_FLOAT_EQ(wall->FalloffNeededMeters, 169.0f);
    scene.SetFalloff(bed, wall->FalloffNeededMeters);
    EXPECT_FALSE(scene.WallOf(bed).has_value()) << "the named Falloff leaves a wall";
}

// A corridor on the ground (it cuts 0.4 m) whose wide falloff reaches the flank of a hill makes its wall where the ramp
// meets the hill, not at its edge. One meter under the named Falloff, the notice names the rising ground, gives no
// depth of the edge, which alone makes no wall, and offers no target fix, which leaves that wall.
TEST(TerrainFlattenWall, AWallWhereTheFalloffMeetsRisingGroundIsNamedSo)
{
    FlattenWallScene scene;
    // A hill 300 m high whose 60 m flank, about 77 degrees at its steepest, starts 60 m east of the corridor.
    scene.AddBlock(kCorridorX + 320.0f, 500.0f, 200.0f, 400.0f, 300.0f, /*falloff*/ 60.0f);
    const ECS::EntityHandle bed =
        scene.AddCorridor(-0.4f, kBedRadius, 140.0f, Flatten(TerrainModifierBlend::Min, 0.0f));
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value()) << "the 140 m falloff does not reach the hill";
    ASSERT_TRUE(wall->FalloffClears);
    const float32 under = wall->FalloffNeededMeters - 1.0f;
    scene.SetFalloff(bed, under);
    const std::optional<FlattenWall> underWall = scene.WallOf(bed);
    ASSERT_TRUE(underWall.has_value()) << "Falloff " << under << " m removes the wall too";
    EXPECT_FALSE(underWall->DropMakesWall);
    EXPECT_TRUE(underWall->Cut);
    const std::string text = DescribeFlattenWall(*underWall);
    EXPECT_EQ(text.find(" 0 m"), std::string::npos) << text;
    EXPECT_NE(text.find("falloff of this corridor meets ground that rises, which makes a wall of"), std::string::npos)
        << text;
    EXPECT_EQ(text.find("spline's points"), std::string::npos) << "the target fix leaves this wall: " << text;
}

// A volume is blamed only for the change that it makes: two corridors on one line each cut 12 m with a 9 m falloff, a
// change of about 63 degrees, though the ground after both is about 76 degrees steep. One 24 m cut alone reports its wall.
TEST(TerrainFlattenWall, TwoCutsOnOneLineAreNotBlamedForTheWallThatTheyMakeTogether)
{
    {
        FlattenWallScene scene;
        scene.MoveTerrainY(24.0f);
        const ECS::EntityHandle first =
            scene.AddCorridor(12.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f), /*priority*/ 0.0f);
        const ECS::EntityHandle second =
            scene.AddCorridor(0.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f), /*priority*/ 1.0f);
        EXPECT_FALSE(scene.WallOf(first).has_value());
        EXPECT_FALSE(scene.WallOf(second).has_value()) << "the second cut was blamed for the wall of both";
    }
    FlattenWallScene control;
    control.MoveTerrainY(24.0f);
    const ECS::EntityHandle alone =
        control.AddCorridor(0.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f));
    const std::optional<FlattenWall> wall = control.WallOf(alone);
    ASSERT_TRUE(wall.has_value());
    EXPECT_NEAR(wall->SlopeDegrees, Degrees(std::atan(MiddleOfRampSlope(24.0f, kBedFalloff))), 0.1f);
}

// When no Falloff that the measure tried removes the wall, the notice leads with the widest one that it tried and
// gives the target fix as the only fix.
TEST(TerrainFlattenWall, AWallThatNoTriedFalloffRemovesNamesTheTargetFixAlone)
{
    FlattenWall wall;
    wall.SplineShape = true;
    wall.DropMeters = 1340.0f;
    wall.RampMeters = 9.0f;
    wall.SlopeDegrees = 89.6f;
    wall.FalloffNeededMeters = 612.0f;
    wall.FalloffClears = false;
    EXPECT_EQ(DescribeFlattenWall(wall),
              "Even a Falloff of 612 m leaves this wall. This corridor cuts 1340 m below the ground with a 9 m falloff, "
              "which makes a wall of 90 degrees that the terrain cannot draw cleanly. Put the spline's points on the "
              "ground and set Height Offset to the depth that you want (for example -3 m).");
}

// When the ramp meets rising ground and no tried Falloff clears, the notice ends with the fix that is left: a narrower
// Falloff, whose ramp stops before the slope.
TEST(TerrainFlattenWall, AWallOnRisingGroundThatNoTriedFalloffRemovesNamesANarrowerFalloff)
{
    FlattenWall wall;
    wall.SplineShape = true;
    wall.DropMakesWall = false;
    wall.DropMeters = 0.4f;
    wall.RampMeters = 120.0f;
    wall.SlopeDegrees = 82.0f;
    wall.FalloffNeededMeters = 612.0f;
    wall.FalloffClears = false;
    EXPECT_EQ(DescribeFlattenWall(wall),
              "Even a Falloff of 612 m leaves this wall. The 120 m falloff of this corridor meets ground that rises, "
              "which makes a wall of 82 degrees that the terrain cannot draw cleanly. A narrower Falloff that stops "
              "before the slope removes this wall.");
}

// A corridor 30 m under flat ground beside ground that climbs 10 m a meter from its edge: each wider ramp reaches
// higher ground and asks for more, so no Falloff that the measure tries removes the wall. The notice says so and names
// no Falloff that clears.
TEST(TerrainFlattenWall, ACutBesideGroundAsSteepAsACliffNamesNoFalloffThatClears)
{
    // The corridor's east edge is at x 516.5 m; the ground climbs from there.
    FlattenWallScene scene(SceneHost::Editor, std::make_unique<GroundRisingEast>(kCorridorX + kBedRadius, 10.0f));
    const ECS::EntityHandle bed =
        scene.AddCorridor(-30.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f));
    const std::optional<FlattenWall> wall = scene.WallOf(bed);
    ASSERT_TRUE(wall.has_value());
    EXPECT_FALSE(wall->FalloffClears);
    EXPECT_GT(wall->FalloffNeededMeters, kBedFalloff);
    const std::string text = DescribeFlattenWall(*wall);
    EXPECT_EQ(text.rfind("Even a Falloff of ", 0), 0u) << text;
    EXPECT_EQ(text.find("Set Falloff"), std::string::npos) << text;
    EXPECT_NE(text.find("Put the spline's points on the ground"), std::string::npos) << text;
}

namespace
{
// The lines of `lines` about flatten walls.
std::vector<std::string> WallLines(const std::vector<std::string>& lines)
{
    std::vector<std::string> walls;
    for (const std::string& line : lines)
        if (line.find("flatten volume") != std::string::npos)
            walls.push_back(line);
    return walls;
}
} // namespace

// The log gives one line for each terrain: how many volumes make a wall and the name of the worst. A world reset (a
// scene load, the end of Play) logs it again.
TEST(TerrainFlattenWall, TheLogGivesOneLineForEachTerrainAndAgainAfterAWorldReset)
{
    FlattenWallScene scene;
    scene.MoveTerrainY(380.0f);
    const ECS::EntityHandle deep = scene.AddCorridor(34.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f));
    const ECS::EntityHandle shallower = scene.AddCorridor(200.0f, kBedRadius, kBedFalloff,
                                                          Flatten(TerrainModifierBlend::Min, 0.0f), 0.0f,
                                                          {.X = kCorridorX + 100.0f});
    scene.SetName(deep, "Longwater Bed");
    scene.SetName(shallower, "Eastbrook Mouth");
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    ASSERT_TRUE(scene.WallOf(deep).has_value());
    ASSERT_TRUE(scene.WallOf(shallower).has_value());
    Logger::Log::Flush();
    std::vector<std::string> lines = WallLines(warnings);
    ASSERT_EQ(lines.size(), 1u) << "one line for the terrain";
    EXPECT_NE(lines.front().find("2 flatten volumes"), std::string::npos) << lines.front();
    EXPECT_NE(lines.front().find("'Longwater Bed'"), std::string::npos) << lines.front();

    scene.World.DeserializeWorld(scene.World.SerializeWorld());
    ASSERT_TRUE(scene.WallOf(deep).has_value());
    Logger::Log::Flush();
    lines = WallLines(warnings);
    EXPECT_EQ(lines.size(), 2u) << "the reset world did not log its walls again";
}

// A game starts no measure of the walls and logs none, also with a job pool: the measure is the Editor's.
TEST(TerrainFlattenWall, AGameStartsNoMeasureOfTheWalls)
{
    JobSystem::WorkStealingThreadPool pool(2);
    FlattenWallScene scene(SceneHost::Game);
    scene.World.SetJobSystem(&pool);
    scene.MoveTerrainY(380.0f);
    const ECS::EntityHandle bed = scene.AddCorridor(34.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f));
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    const uint64 revision = FlattenWallRevision();
    EXPECT_FALSE(scene.WallOf(bed).has_value());
    scene.WaitForMeasures();
    EXPECT_FALSE(scene.WallOf(bed).has_value()) << "a game measured the walls";
    EXPECT_EQ(FlattenWallRevision(), revision);
    Logger::Log::Flush();
    EXPECT_TRUE(WallLines(warnings).empty()) << WallLines(warnings).front();
}

// A terrain set made again (a new size) starts with no walls of its own. The revision still moves past every value
// that a reader read, so a notice that showed the old set's walls reads the new set's.
TEST(TerrainFlattenWall, ATerrainSetMadeAgainMovesTheRevisionOn)
{
    FlattenWallScene scene;
    scene.MoveTerrainY(380.0f);
    const ECS::EntityHandle bed = scene.AddCorridor(34.0f, kBedRadius, kBedFalloff, Flatten(TerrainModifierBlend::Min, 0.0f));
    ASSERT_TRUE(scene.WallOf(bed).has_value());
    const uint64 shown = FlattenWallRevision();
    scene.MakeTerrainSetAgain();
    ASSERT_TRUE(scene.WallOf(bed).has_value());
    EXPECT_GT(FlattenWallRevision(), shown) << "the new set's measure reads as the old set's";
}
