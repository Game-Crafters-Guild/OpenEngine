// A large plane centered on the origin keeps the bake frame anchor 0. A modifier near its far edge bakes where its
// entity stands, within 1 mm, and the bake near the origin keeps its bytes.

#include <gtest/gtest.h>

#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/WorldPosition.h"
#include "PageStreaming/PageAddress.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/TerrainColorMap/TerrainColorMap.h"
#include "TerrainECS/TerrainGrass/TerrainGrassField.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceBakeInputs.h"
#include "TerrainECS/TileCompose.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <memory>
#include <span>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

constexpr float32 kHeightScale = 64.0f;
// 2^20 m at one sample per meter: 1,024 tiles of 1,024 m on each axis, the corner at -524,288 m. Lattice sample g
// on an axis lies at kPlaneCorner + g meters.
constexpr float32 kPlaneMeters = 1048576.0f;
constexpr float64 kPlaneCorner = -524288.0;
constexpr float32 kFlattenRadius = 20.0f;
constexpr float32 kFlattenFalloff = 8.0f;
constexpr float32 kFlattenTarget = 20.0f;
// The composed block around a flatten, in samples on each axis.
constexpr uint32 kBlockSamples = 72;
// The terrain 0.3 m east and 0.45 m south of the origin: its corner (-524,287.7, -524,288.45) is not a 32-bit value,
// so its 32-bit corner is 12.5 mm from the exact corner on each axis.
const Mathematics::WorldPosition kOffsetTerrain{0.3, 0.0, -0.45};

// One world with a terrain service, a large plane centered on the origin, circle flattens and a modifier system.
// No tile is resident: the ground comes from ComposeTiledGroundBlock.
struct LargePlane
{
    struct Services
    {
        Services()
        {
            if (TerrainService::IsInitialized())
                TerrainService::Shutdown();
            TerrainService::Initialize();
        }
        ~Services() { TerrainService::Shutdown(); }
    };

    Services Scoped; // first: the world and the system go before the service
    ECS::World World;
    TerrainModifierSystem System;
    TiledTerrainHandle Handle{};
    TiledTerrainData* Tiled = nullptr;
    ECS::EntityHandle TerrainEntity{};
    // The exact world position of lattice sample (0, 0), Y 0.
    Mathematics::WorldPosition Corner{kPlaneCorner, 0.0, kPlaneCorner};

    explicit LargePlane(std::initializer_list<Mathematics::WorldPosition> flattens)
    {
        EnableTerrainModifierLifecycleEvents(World);
        TerrainService& svc = TerrainService::Get();
        TiledTerrainConfig config{};
        config.WorldSizeX = kPlaneMeters;
        config.WorldSizeZ = kPlaneMeters;
        config.HeightScale = kHeightScale;
        config.SamplesPerMeter = 1.0f;
        const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
        Handle = handle;
        Tiled = svc.GetTiledTerrainData(handle);

        TerrainEntity = World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = kPlaneMeters;
        terrain.SizeZ = kPlaneMeters;
        terrain.HeightScale = kHeightScale;
        terrain.SamplesPerMeter = 1.0f;
        terrain.TiledTerrainHandle = handle.Index;
        terrain.TiledTerrainGeneration = handle.Generation;
        World.AddComponentImmediate<Components::Terrain>(TerrainEntity, terrain);
        World.AddComponentImmediate<Components::WorldTransform>(TerrainEntity, Components::WorldTransform{});

        for (const Mathematics::WorldPosition& at : flattens)
            AddFlatten(at);
        System.Update(World, 1.0f / 60.0f);
    }

    // Puts the terrain's center at `at`. The next Update bakes it there.
    void MoveTerrainTo(const Mathematics::WorldPosition& at)
    {
        World.GetComponentForWrite<Components::WorldTransform>(TerrainEntity)->Position = at;
        Corner = Mathematics::WorldPosition{kPlaneCorner + at.X, 0.0, kPlaneCorner + at.Z};
    }

    // A circle volume at `at` with no effect.
    ECS::EntityHandle AddCircle(const Mathematics::WorldPosition& at, float32 radius, float32 falloff)
    {
        const ECS::EntityHandle e = World.CreateEntity();
        Components::TerrainModifierVolume volume{};
        volume.Shape = Components::TerrainVolumeShape::Circle;
        volume.Radius = radius;
        volume.Falloff = falloff;
        World.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
        Components::WorldTransform xf{};
        xf.Position = at;
        World.AddComponentImmediate<Components::WorldTransform>(e, xf);
        return e;
    }

    void AddFlatten(const Mathematics::WorldPosition& at)
    {
        Components::TerrainFlattenEffect flatten{};
        flatten.TargetHeight = kFlattenTarget;
        World.AddComponentImmediate(AddCircle(at, kFlattenRadius, kFlattenFalloff), flatten);
    }

    // The modifier update after volumes were added: the lifecycle swap, then the bake and the publish.
    void Update()
    {
        World.SwapLifecycleEvents();
        System.Update(World, 1.0f / 60.0f);
    }

    // The splat of tile `coord`, composed with its heights from the published stack.
    std::vector<uint8> ComposeTileSplat(TileCoord coord) const
    {
        ModifierBakeInputs inputs;
        FillModifierBakeInputs(Tiled->GetPlacement(), kHeightScale, 0.0f, Tiled->GatheredModifierStack, inputs);
        const float32 tileSize = Tiled->Config.TileWorldSize;
        const TileComposeRequest request{.TileWorldOriginX = TileWorldOrigin(inputs.WorldOriginX, coord.X, tileSize),
                                         .TileWorldOriginZ = TileWorldOrigin(inputs.WorldOriginZ, coord.Z, tileSize)};
        ComposedTile tile;
        ComposeTile(inputs, request, tile, nullptr);
        return tile.Splatmap;
    }

    std::vector<float32> ComposeBlock(int64 firstX, int64 firstZ, uint32 countX, uint32 countZ) const
    {
        std::vector<float32> heights;
        EXPECT_TRUE(System.ComposeTiledGroundBlock(*Tiled, kHeightScale, 0.0f, firstX, firstZ, countX, countZ, heights));
        return heights;
    }
};

// The lattice sample at or below `meters`, on one axis whose lattice corner is at `corner`.
int64 LatticeSampleAt(float64 meters, float64 corner = kPlaneCorner)
{
    return static_cast<int64>(std::floor(meters - corner));
}

// The first lattice sample of the block centered on a flatten at `meters`, on one axis.
int64 BlockFirst(float64 meters, float64 corner = kPlaneCorner)
{
    return LatticeSampleAt(meters, corner) - static_cast<int64>(kBlockSamples / 2u);
}

// The inverse of the cubic smoothstep t * t * (3 - 2 t) on [0, 1].
float64 InverseSmoothstep(float64 weight)
{
    return 0.5 - std::sin(std::asin(1.0 - 2.0 * weight) / 3.0);
}

// The largest difference, in meters, between the distance from the flatten's center that a sample's height in its
// falloff ramp gives and the exact distance from the sample to the flatten's exact position, with the count of
// samples measured. Only the samples whose exact X is in [minX, maxX] count.
struct PlacementError
{
    float64 MaxMeters = 0.0;
    uint32 Samples = 0;
};

PlacementError MeasurePlacement(const LargePlane& plane, const Mathematics::WorldPosition& flatten,
                                float64 minX = -std::numeric_limits<float64>::infinity(),
                                float64 maxX = std::numeric_limits<float64>::infinity())
{
    const int64 firstX = BlockFirst(flatten.X, plane.Corner.X);
    const int64 firstZ = BlockFirst(flatten.Z, plane.Corner.Z);
    const std::vector<float32> heights = plane.ComposeBlock(firstX, firstZ, kBlockSamples, kBlockSamples);
    PlacementError error;
    for (uint32 z = 0; z < kBlockSamples; ++z)
        for (uint32 x = 0; x < kBlockSamples; ++x)
        {
            const float64 weight = static_cast<float64>(heights[z * kBlockSamples + x]) * kHeightScale / kFlattenTarget;
            if (weight < 0.05 || weight > 0.95)
                continue;
            // The ramp is smoothstep(1 + distFromEdge / falloff) outside the radius.
            const float64 implied = kFlattenRadius - (InverseSmoothstep(weight) - 1.0) * kFlattenFalloff;
            const float64 sampleX = plane.Corner.X + static_cast<float64>(firstX + x);
            const float64 sampleZ = plane.Corner.Z + static_cast<float64>(firstZ + z);
            if (sampleX < minX || sampleX > maxX)
                continue;
            const float64 exact = std::hypot(sampleX - flatten.X, sampleZ - flatten.Z);
            error.MaxMeters = std::max(error.MaxMeters, std::abs(implied - exact));
            ++error.Samples;
        }
    return error;
}

} // namespace

TEST(TerrainLargePlaneBake, AFlattenNearTheOriginOfALargePlaneBakesWhereItsEntityStands)
{
    // The control of the measurement: near the origin the frame values are exact to a micrometer.
    const Mathematics::WorldPosition flatten{1000.3, 0.0, 7.7};
    const LargePlane plane{flatten};
    const PlacementError error = MeasurePlacement(plane, flatten);
    ASSERT_GT(error.Samples, 100u);
    EXPECT_LT(error.MaxMeters, 1.0e-4) << "samples " << error.Samples;
}

TEST(TerrainLargePlaneBake, AFlattenNearTheFarEdgeOfALargePlaneBakesWithin1MillimeterOfItsEntity)
{
    const Mathematics::WorldPosition flatten{520000.3, 0.0, -510000.7};
    const LargePlane plane{flatten};
    const PlacementError error = MeasurePlacement(plane, flatten);
    ASSERT_GT(error.Samples, 100u);
    EXPECT_LT(error.MaxMeters, 1.0e-3) << "worst " << error.MaxMeters * 1000.0 << " mm over " << error.Samples
                                       << " samples";
}

TEST(TerrainLargePlaneBake, AFlattenNearTheFarEdgeOfAPlaneWhoseCornerIsNotA32BitValueBakesWithin1Millimeter)
{
    // A frame value there is 12.5 mm from the exact sample on each axis: the bake reads the exact sample.
    const Mathematics::WorldPosition flatten{520000.75, 0.0, -510000.2};
    LargePlane plane{};
    plane.MoveTerrainTo(kOffsetTerrain);
    plane.AddFlatten(flatten);
    plane.Update();
    const PlacementError error = MeasurePlacement(plane, flatten);
    ASSERT_GT(error.Samples, 100u);
    EXPECT_LT(error.MaxMeters, 1.0e-3) << "worst " << error.MaxMeters * 1000.0 << " mm over " << error.Samples
                                       << " samples";
}

TEST(TerrainLargePlaneBake, OnAPlaneWhoseCornerIsNotA32BitValueTheGroundMovesAtTheNearBandEdge)
{
    // Inside the near band a sample keeps the 32-bit corner, 12.5 mm from the exact corner on each axis; past it a
    // sample takes its exact position. A flatten across the band's edge at x = 16,384 m shows both sides, and its
    // bytes are pinned so that a change of either side is seen.
    const Mathematics::WorldPosition flatten{16384.75, 0.0, 7.2};
    LargePlane plane{};
    plane.MoveTerrainTo(kOffsetTerrain);
    plane.AddFlatten(flatten);
    plane.Update();
    const float64 band = Mathematics::kNearOriginFrameMeters;
    const PlacementError inside = MeasurePlacement(plane, flatten, -std::numeric_limits<float64>::infinity(), band);
    const PlacementError outside = MeasurePlacement(plane, flatten, band, std::numeric_limits<float64>::infinity());
    ASSERT_GT(inside.Samples, 100u);
    ASSERT_GT(outside.Samples, 100u);
    EXPECT_GT(inside.MaxMeters, 10.0e-3) << "inside the band: worst " << inside.MaxMeters * 1000.0 << " mm";
    EXPECT_LT(inside.MaxMeters, 18.0e-3) << "inside the band: worst " << inside.MaxMeters * 1000.0 << " mm";
    EXPECT_LT(outside.MaxMeters, 1.0e-3) << "past the band: worst " << outside.MaxMeters * 1000.0 << " mm";

    const std::vector<float32> block = plane.ComposeBlock(BlockFirst(flatten.X, plane.Corner.X),
                                                          BlockFirst(flatten.Z, plane.Corner.Z), kBlockSamples,
                                                          kBlockSamples);
    EXPECT_EQ(Hashing::Fnv1a64(block.data(), block.size() * sizeof(float32)), 3714559689721539160ull);
}

TEST(TerrainLargePlaneBake, AGatherCopiesOnlyTheModifiersThatItMovesIntoAFrameOfTheirOwn)
{
    // A modifier within 16,384 m of the origin has the world as its own frame: the entry is its own frame, with no
    // copy. A modifier near the far edge gets one copy in the frame of its sector.
    const Mathematics::WorldPosition nearFlatten{1000.3, 0.0, 7.7};
    {
        const LargePlane plane{nearFlatten};
        const ModifierStack& stack = *plane.Tiled->GatheredModifierStack;
        ASSERT_EQ(stack.AppliedModifiers.size(), 1u);
        EXPECT_TRUE(stack.OwnFrameModifiers.empty());
        EXPECT_EQ(stack.AppliedModifiers[0].OwnFrame, &stack.AppliedModifiers[0]);
    }
    const LargePlane plane{nearFlatten, Mathematics::WorldPosition{520000.3, 0.0, -510000.7}};
    const ModifierStack& stack = *plane.Tiled->GatheredModifierStack;
    ASSERT_EQ(stack.AppliedModifiers.size(), 2u);
    ASSERT_EQ(stack.OwnFrameModifiers.size(), 1u);
    for (const ResolvedModifier& mod : stack.AppliedModifiers)
        EXPECT_EQ(mod.OwnFrame,
                  mod.ExactPosition.X > Mathematics::kNearOriginFrameMeters ? &stack.OwnFrameModifiers[0] : &mod);
}

namespace
{

constexpr float32 kAreaHalfSide = 50.0f;
constexpr float32 kRoadTarget = 30.0f;
constexpr float32 kSplineRadius = 6.0f;

// A spline of `points` (entity space) on a new entity at `at`, with a volume of `shape` and a flatten. The area's
// flatten grades to its rim (Relative To Volume); the road's levels to kRoadTarget.
ECS::EntityHandle AddSplineVolume(LargePlane& plane, const Mathematics::WorldPosition& at,
                                  std::initializer_list<Mathematics::Vector3> points, bool closed,
                                  Components::TerrainVolumeShape shape, float32 priority)
{
    auto& splines = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle spline = splines.CreateSpline(Spline::SplineType::Linear, closed);
    for (const Mathematics::Vector3& point : points)
        splines.GetSplineData(spline)->AddPoint(point, kSplineRadius);
    splines.RebuildCache(spline);
    const ECS::EntityHandle e = plane.World.CreateEntity();
    Components::SplineComponent splineComponent{};
    splineComponent.SplineDataIndex = spline.Index();
    splineComponent.SplineDataGeneration = spline.Generation();
    plane.World.AddComponentImmediate<Components::SplineComponent>(e, splineComponent);
    Components::TerrainModifierVolume volume{};
    volume.Shape = shape;
    volume.Falloff = kFlattenFalloff;
    volume.Priority = priority;
    plane.World.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
    Components::WorldTransform xf{};
    xf.Position = at;
    plane.World.AddComponentImmediate<Components::WorldTransform>(e, xf);
    Components::TerrainFlattenEffect flatten{};
    const bool area = shape == Components::TerrainVolumeShape::SplineArea;
    flatten.UseVolumeHeight = area;
    flatten.TargetHeight = area ? 0.0f : kRoadTarget;
    plane.World.AddComponentImmediate(e, flatten);
    return e;
}

// The ground at the lattice sample at or below the point `offsetX`, `offsetZ` from `center`, in meters.
float64 GroundNear(LargePlane& plane, const Mathematics::WorldPosition& center, float64 offsetX, float64 offsetZ)
{
    const std::vector<float32> ground =
        plane.ComposeBlock(LatticeSampleAt(center.X + offsetX), LatticeSampleAt(center.Z + offsetZ), 1u, 1u);
    return static_cast<float64>(ground[0]) * kHeightScale;
}

// The ground of an area at two points, in meters.
struct AreaGround
{
    float64 Inside = 0.0;     // 30 m north of the center
    float64 InRoadFade = 0.0; // in the road's fade at the west opening
};

// The ground of a square area at `center`, whose rim is at Y 0, with a road from west to east across it whose entity
// stands 1,200 m east of the area: in another 1,024 m sector. The area's surface takes the road's target where the road
// crosses the rim, so the points stand above 0.
AreaGround AreaGroundNearItsOpenings(const Mathematics::WorldPosition& center)
{
    struct SplineServices
    {
        SplineServices()
        {
            if (SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Shutdown();
            SplineECS::SplineService::Initialize();
        }
        ~SplineServices() { SplineECS::SplineService::Shutdown(); }
    } splineServices;
    LargePlane plane{};
    const float32 h = kAreaHalfSide;
    AddSplineVolume(plane, center, {{-h, 0.0f, -h}, {h, 0.0f, -h}, {h, 0.0f, h}, {-h, 0.0f, h}}, true,
                    Components::TerrainVolumeShape::SplineArea, 0.0f);
    const Mathematics::WorldPosition roadAt{center.X + 1200.0, 0.0, center.Z};
    AddSplineVolume(plane, roadAt, {{-1500.0f, 0.0f, 0.0f}, {-900.0f, 0.0f, 0.0f}}, false,
                    Components::TerrainVolumeShape::SplinePath, 1.0f);
    plane.Update();
    return AreaGround{.Inside = GroundNear(plane, center, 0.0, 30.0),
                      .InRoadFade = GroundNear(plane, center, 2.0 - kAreaHalfSide, 9.0)};
}

} // namespace

TEST(TerrainLargePlaneBake, AnAreaPastTheNearBandReadsTheRoadAtItsOpeningInItsOwnFrame)
{
    // Near the origin the area, the road and the ground share the world frame. Both centers sit 0.3 m below a lattice
    // sample on each axis, so the two points stand at the same place in their areas.
    const AreaGround nearGround = AreaGroundNearItsOpenings(Mathematics::WorldPosition{1000.3, 0.0, 7.3});
    ASSERT_GT(nearGround.Inside, 0.01) << "the road at the area's openings does not lift its surface";
    // Near the far edge the area and the road each bake in the frame of their own sector.
    const AreaGround farGround = AreaGroundNearItsOpenings(Mathematics::WorldPosition{520000.3, 0.0, -510000.7});
    EXPECT_NEAR(farGround.Inside, nearGround.Inside, 1.0e-3);
    // In the road's fade at the west opening the surface follows where the road crosses the rim, so it sees a road
    // read at its 32-bit world position.
    EXPECT_NEAR(farGround.InRoadFade, nearGround.InRoadFade, 1.0e-3);
}

TEST(TerrainLargePlaneBake, TheGroundInsideTheNearBandOfALargePlaneKeepsItsBytes)
{
    // A flatten near the origin, and one outside the band on X whose falloff reaches into it. The samples inside the
    // band (|x| and |z| up to 16,384 m) are pinned to the bake of the row's base.
    const Mathematics::WorldPosition nearFlatten{1000.3, 0.0, 7.7};
    const Mathematics::WorldPosition edgeFlatten{16405.3, 0.0, -200.7};
    const LargePlane plane{nearFlatten, edgeFlatten};

    const std::vector<float32> nearBlock =
        plane.ComposeBlock(BlockFirst(nearFlatten.X), BlockFirst(nearFlatten.Z), kBlockSamples, kBlockSamples);
    // The edge block ends on the last sample inside the band: x = 16,384 m.
    constexpr uint32 kEdgeColumns = 24;
    const int64 lastInBandX = static_cast<int64>(Mathematics::kNearOriginFrameMeters - kPlaneCorner);
    const std::vector<float32> edgeBlock = plane.ComposeBlock(lastInBandX - (kEdgeColumns - 1), BlockFirst(edgeFlatten.Z),
                                                              kEdgeColumns, kBlockSamples);
    const bool edgeReachesBand = std::any_of(edgeBlock.begin(), edgeBlock.end(), [](float32 h) { return h > 0.0f; });
    ASSERT_TRUE(edgeReachesBand) << "the edge flatten never reached the band";

    uint64 hash = Hashing::Fnv1a64(nearBlock.data(), nearBlock.size() * sizeof(float32));
    hash = Hashing::Fnv1a64(edgeBlock.data(), edgeBlock.size() * sizeof(float32), hash);
    EXPECT_EQ(hash, 18192517903810044363ull);
}

namespace
{

constexpr uint32 kTileSamples = 1025;
// A falloff of half a meter: the weight of a sample on the ramp moves by 1/30 for each 10 mm of its distance.
constexpr float32 kSharpFalloff = 0.5f;
// The splat window around a center, in texels on each axis.
constexpr int32 kSplatWindow = 48;

// A paint of layer 1 on `volume`.
void AddPaint(LargePlane& plane, ECS::EntityHandle volume)
{
    Components::TerrainPaintLayerEffect paint{};
    paint.LayerIndex = 1;
    paint.Strength = 1.0f;
    plane.World.AddComponentImmediate(volume, paint);
}

// One surface rule with no condition, of material slot 2, on `volume`.
void AddUnconditionalRule(LargePlane& plane, ECS::EntityHandle volume)
{
    Components::TerrainSurfaceRulesEffect rules{};
    rules.RuleCount = 1;
    rules.Rules[0].MaterialSlot = 2;
    plane.World.AddComponentImmediate(volume, rules);
}

// The tile of a large plane that holds `meters` on one axis whose lattice corner is at `corner`.
int32 TileAt(float64 meters, float64 corner = kPlaneCorner)
{
    return static_cast<int32>(LatticeSampleAt(meters, corner) / static_cast<int64>(kTileSamples - 1u));
}

// Channel `channel` of the splat texels in a window around `center` on a large plane centered at `terrainAt` with one
// circle of radius 20 m and a sharp falloff at `center`, carrying the effect that `addEffect` gives it.
std::vector<uint8> SplatWindowAround(const Mathematics::WorldPosition& center, void (*addEffect)(LargePlane&, ECS::EntityHandle),
                                     uint32 channel, const Mathematics::WorldPosition& terrainAt = {})
{
    LargePlane plane{};
    if (terrainAt != Mathematics::WorldPosition{})
        plane.MoveTerrainTo(terrainAt);
    addEffect(plane, plane.AddCircle(center, kFlattenRadius, kSharpFalloff));
    plane.Update();
    const TileCoord coord{TileAt(center.X, plane.Corner.X), TileAt(center.Z, plane.Corner.Z)};
    const std::vector<uint8> splat = plane.ComposeTileSplat(coord);
    EXPECT_EQ(splat.size(), static_cast<std::size_t>(kTileSamples) * kTileSamples * 4u);
    const int64 tileFirstX = static_cast<int64>(coord.X) * (kTileSamples - 1u);
    const int64 tileFirstZ = static_cast<int64>(coord.Z) * (kTileSamples - 1u);
    const int64 firstX = LatticeSampleAt(center.X, plane.Corner.X) - tileFirstX - kSplatWindow / 2;
    const int64 firstZ = LatticeSampleAt(center.Z, plane.Corner.Z) - tileFirstZ - kSplatWindow / 2;
    std::vector<uint8> window;
    for (int64 z = firstZ; z < firstZ + kSplatWindow; ++z)
        for (int64 x = firstX; x < firstX + kSplatWindow; ++x)
            window.push_back(splat[(static_cast<std::size_t>(z) * kTileSamples + static_cast<std::size_t>(x)) * 4u + channel]);
    return window;
}

// The largest difference of two windows, and the count of texels where the near window holds a weight.
struct WindowDifference
{
    int32 Max = 0;
    uint32 Painted = 0;
};

WindowDifference CompareWindows(const std::vector<uint8>& nearWindow, const std::vector<uint8>& farWindow)
{
    WindowDifference difference;
    for (std::size_t i = 0; i < nearWindow.size(); ++i)
    {
        difference.Max = std::max(difference.Max, std::abs(static_cast<int32>(nearWindow[i]) - farWindow[i]));
        difference.Painted += nearWindow[i] != 0u ? 1u : 0u;
    }
    return difference;
}

// Both centers sit 0.3 m below a lattice sample on each axis, so each texel stands at the same place in its circle.
const Mathematics::WorldPosition kNearCenter{1000.3, 0.0, 107.3};
const Mathematics::WorldPosition kFarCenter{520000.3, 0.0, -510000.7};
// On the plane at kOffsetTerrain a lattice sample on X is 0.3 m past a whole meter and one on Z 0.55 m: this center sits
// 0.3 m past a lattice sample on each axis, as kNearCenter does on the plane at the origin.
const Mathematics::WorldPosition kFarCenterOnTheOffsetPlane{520000.6, 0.0, -510000.15};

} // namespace

TEST(TerrainLargePlaneBake, APaintNearTheFarEdgeOfALargePlaneMatchesTheSamePaintNearTheOrigin)
{
    const WindowDifference difference =
        CompareWindows(SplatWindowAround(kNearCenter, AddPaint, 1u), SplatWindowAround(kFarCenter, AddPaint, 1u));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a painted texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, ASurfaceRuleNearTheFarEdgeOfALargePlaneMatchesTheSameRuleNearTheOrigin)
{
    const WindowDifference difference = CompareWindows(SplatWindowAround(kNearCenter, AddUnconditionalRule, 2u),
                                                       SplatWindowAround(kFarCenter, AddUnconditionalRule, 2u));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a ruled texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, APaintNearTheFarEdgeOfAPlaneWhoseCornerIsNotA32BitValueMatchesTheSamePaintNearTheOrigin)
{
    const WindowDifference difference =
        CompareWindows(SplatWindowAround(kNearCenter, AddPaint, 1u),
                       SplatWindowAround(kFarCenterOnTheOffsetPlane, AddPaint, 1u, kOffsetTerrain));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a painted texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, TheSplatInsideTheNearBandOfALargePlaneKeepsItsBytes)
{
    // A paint and a rule outside the band on X whose falloffs reach into it, and a paint inside it. Tile (527, 511)
    // spans x 15,360 to 16,384 m: every texel is in the band. Pinned to the splat of step A's head.
    LargePlane plane{};
    AddPaint(plane, plane.AddCircle(Mathematics::WorldPosition{16405.3, 0.0, -200.7}, kFlattenRadius, kFlattenFalloff));
    AddUnconditionalRule(plane, plane.AddCircle(Mathematics::WorldPosition{16390.3, 0.0, -300.7}, 30.0f, kFlattenFalloff));
    AddPaint(plane, plane.AddCircle(Mathematics::WorldPosition{15500.3, 0.0, -500.7}, kFlattenRadius, kFlattenFalloff));
    plane.Update();
    const std::vector<uint8> splat = plane.ComposeTileSplat(TileCoord{527, 511});
    ASSERT_EQ(splat.size(), static_cast<std::size_t>(kTileSamples) * kTileSamples * 4u);
    EXPECT_EQ(Hashing::Fnv1a64(splat.data(), splat.size()), 15540225708973619363ull);
}

TEST(TerrainLargePlaneBake, ARulesVolumePastTheNearBandPacksForTheGpuSplat)
{
    // The splat kernel evaluates a texel past the near band in the volume's own frame, as the CPU splat does, so a box
    // that leaves the band packs as a box inside it does.
    Components::TerrainSurfaceRulesEffect block{};
    block.RuleCount = 1;
    ResolvedModifier volume{};
    volume.ModType = ResolvedModifier::Type::Volume;
    volume.Shape = Components::TerrainModifierShape::Circle;
    volume.Radius = kFlattenRadius;
    volume.Falloff = kFlattenFalloff;
    ResolvedEffect rules{};
    rules.EffectKind = ResolvedEffect::Kind::Rules;
    rules.Rules.Rules = block.Rules;
    rules.Rules.RuleCount = block.RuleCount;
    rules.Rules.RespectClaims = false;
    volume.Effects.push_back(rules);
    volume.BoundsMinX = 16384.0f - 56.0f;
    volume.BoundsMaxX = 16384.0f;
    volume.BoundsMinZ = -28.0f;
    volume.BoundsMaxZ = 28.0f;
    std::vector<SurfaceRuleGpu> gpuRules;
    std::vector<SurfaceRuleConditionGpu> gpuConditions;
    EXPECT_TRUE(PackSurfaceRulesForGpuSplat({volume}, gpuRules, gpuConditions));
    volume.BoundsMaxX = std::nextafter(16384.0f, 20000.0f);
    EXPECT_TRUE(PackSurfaceRulesForGpuSplat({volume}, gpuRules, gpuConditions));
    ASSERT_EQ(gpuRules.size(), 1u);
    EXPECT_EQ(gpuRules[0].HasOwnFrame, 0u) << "a volume with no own frame reads the frame values only";

    // The row carries the volume's own frame, which a texel past the band reads.
    ResolvedModifier own = volume;
    own.Position = Mathematics::Vector3(-191.7f, 0.0f, -48.7f);
    own.FrameAnchorX = 520192.0f;
    own.FrameAnchorZ = -509952.0f;
    volume.OwnFrame = &own;
    ASSERT_TRUE(PackSurfaceRulesForGpuSplat({volume}, gpuRules, gpuConditions));
    EXPECT_EQ(gpuRules[0].HasOwnFrame, 1u);
    EXPECT_EQ(gpuRules[0].OwnCenterX, -191.7f);
    EXPECT_EQ(gpuRules[0].OwnCenterZ, -48.7f);
    EXPECT_EQ(gpuRules[0].OwnSectorX, 508); // 508 x 1,024 m = 520,192 m
    EXPECT_EQ(gpuRules[0].OwnSectorZ, -498);
}

namespace
{

// A red Color effect at full strength on `volume`.
void AddColor(LargePlane& plane, ECS::EntityHandle volume)
{
    Components::TerrainColorEffect color{};
    color.Color = ColorLinear{1.0f, 0.0f, 0.0f};
    color.Strength = 1.0f;
    plane.World.AddComponentImmediate(volume, color);
}

// A grass region on `volume` that lowers the blades to nothing.
void AddGrassRegion(LargePlane& plane, ECS::EntityHandle volume)
{
    Components::TerrainGrassEffect grass{};
    grass.HeightScale = 0.0f;
    plane.World.AddComponentImmediate(volume, grass);
}

// Which field of the bake a window reads: the color map's weight, or the grass field's height target.
enum class SurfaceField : uint8
{
    Color,
    Grass
};

// The resident tile `coord` of `plane`.
const TerrainTileData& ResidentTile(const LargePlane& plane, TileCoord coord)
{
    const auto it = plane.Tiled->Tiles.find(coord);
    EXPECT_TRUE(it != plane.Tiled->Tiles.end() && it->second);
    return *it->second;
}

// Makes the tiles `coords` resident at full detail, then runs the modifier updates that bake them, their color maps
// and their grass fields.
void BakeResidentTiles(LargePlane& plane, const std::vector<TileCoord>& coords)
{
    for (const TileCoord coord : coords)
        TerrainService::Get().LoadTile(plane.Handle, coord)->LodState = TileLodState::Full;
    plane.Update();
    plane.System.WaitForGrassComposeForTests();
    plane.Update();
}

// The value of `field` at a texel, as a weight: the color map's alpha, or 255 less the grass height target.
uint8 FieldWeight(std::span<const uint8> texels, std::size_t texel, SurfaceField field)
{
    return field == SurfaceField::Color ? texels[texel * kTerrainColorMapChannels + 3u]
                                        : static_cast<uint8>(255u - texels[texel * kTerrainGrassFieldChannels]);
}

// The weight of `field` at lattice sample (sampleX, sampleZ), from the resident tile that holds it.
uint8 TileFieldWeight(const LargePlane& plane, int64 sampleX, int64 sampleZ, SurfaceField field)
{
    const int64 interior = kTileSamples - 1u;
    const TileCoord coord{static_cast<int32>(sampleX / interior), static_cast<int32>(sampleZ / interior)};
    const TerrainTileData& tile = ResidentTile(plane, coord);
    const TerrainFieldData& data =
        field == SurfaceField::Color ? static_cast<const TerrainFieldData&>(tile.ColorMap) : tile.GrassField;
    EXPECT_TRUE(data.IsActive());
    if (!data.IsActive())
        return 0u;
    const std::size_t texel = static_cast<std::size_t>(sampleZ - coord.Z * interior) * data.Width +
                              static_cast<std::size_t>(sampleX - coord.X * interior);
    return FieldWeight(data.Pixels, texel, field);
}

// The weights of `field` in a window around `center` on a large plane centered at `terrainAt` with one circle of radius
// 20 m and a sharp falloff at `center` that carries the effect of `field`, from the resident tiles under the window.
std::vector<uint8> TileWindowAround(const Mathematics::WorldPosition& center, SurfaceField field,
                                    const Mathematics::WorldPosition& terrainAt = {})
{
    LargePlane plane{};
    if (terrainAt != Mathematics::WorldPosition{})
        plane.MoveTerrainTo(terrainAt);
    const ECS::EntityHandle volume = plane.AddCircle(center, kFlattenRadius, kSharpFalloff);
    if (field == SurfaceField::Color)
        AddColor(plane, volume);
    else
        AddGrassRegion(plane, volume);
    const int64 firstX = LatticeSampleAt(center.X, plane.Corner.X) - kSplatWindow / 2;
    const int64 firstZ = LatticeSampleAt(center.Z, plane.Corner.Z) - kSplatWindow / 2;
    const int64 interior = kTileSamples - 1u;
    std::vector<TileCoord> coords;
    for (const int64 z : {firstZ, firstZ + kSplatWindow - 1})
        for (const int64 x : {firstX, firstX + kSplatWindow - 1})
        {
            const TileCoord coord{static_cast<int32>(x / interior), static_cast<int32>(z / interior)};
            if (std::find(coords.begin(), coords.end(), coord) == coords.end())
                coords.push_back(coord);
        }
    BakeResidentTiles(plane, coords);
    std::vector<uint8> window;
    for (int64 z = firstZ; z < firstZ + kSplatWindow; ++z)
        for (int64 x = firstX; x < firstX + kSplatWindow; ++x)
            window.push_back(TileFieldWeight(plane, x, z, field));
    return window;
}

// The level-0 grass or color surface page of `plane` that holds lattice sample (sampleX, sampleZ), in `outAddress`.
// The color page lies over an unwritten splat page.
std::vector<uint8> BakeSurfacePage(const LargePlane& plane, int64 sampleX, int64 sampleZ, SurfaceField field,
                                   PageStreaming::PageAddress& outAddress)
{
    const std::shared_ptr<const TerrainSurfaceBakeInputs> inputs =
        plane.System.SnapshotSurfaceBake(*plane.Tiled, plane.Tiled->Config.HeightScale, TerrainColorGroundWrite{});
    const uint32 samples = plane.Tiled->Config.TilesPerAxisX * (kTileSamples - 1u) + 1u;
    const std::vector<PageStreaming::PageStoreLevel> levels = PageStreaming::BuildPageStoreLevels(samples, samples);
    outAddress = PageStreaming::PageAddress{0u, 0u, static_cast<uint32>(sampleX / PageStreaming::kPageOwnedSamples),
                                            static_cast<uint32>(sampleZ / PageStreaming::kPageOwnedSamples)};
    std::vector<uint8> texels;
    if (field == SurfaceField::Grass)
    {
        EXPECT_TRUE(TerrainModifierSystem::BakeSurfaceGrassPage(*inputs, outAddress, levels[0], texels));
        return texels;
    }
    const uint32 stride = PageStreaming::PageStrideTexels(PageStreaming::PageFieldFormat::Rgba8Srgb);
    const std::vector<uint8> splat(static_cast<std::size_t>(stride) * stride * 4u, 0u);
    EXPECT_TRUE(TerrainModifierSystem::BakeSurfaceColorPage(*inputs, outAddress, levels[0], splat, texels));
    return texels;
}

// The weights of `field` in a window around `center` on a large plane with one circle as TileWindowAround makes it,
// from the level-0 surface page that holds `center`.
std::vector<uint8> PageWindowAround(const Mathematics::WorldPosition& center, SurfaceField field)
{
    LargePlane plane{};
    const ECS::EntityHandle volume = plane.AddCircle(center, kFlattenRadius, kSharpFalloff);
    if (field == SurfaceField::Color)
        AddColor(plane, volume);
    else
        AddGrassRegion(plane, volume);
    plane.Update();
    const int64 sampleX = LatticeSampleAt(center.X);
    const int64 sampleZ = LatticeSampleAt(center.Z);
    PageStreaming::PageAddress address;
    const std::vector<uint8> texels = BakeSurfacePage(plane, sampleX, sampleZ, field, address);
    const PageStreaming::PageFieldFormat format = field == SurfaceField::Color
                                                      ? PageStreaming::PageFieldFormat::Rgba8Srgb
                                                      : PageStreaming::PageFieldFormat::Rg8;
    const int64 stride = PageStreaming::PageStrideTexels(format);
    // Stride sample j of a page holds lattice sample page * kPageOwnedSamples - apron + j.
    const int64 apron = (stride - PageStreaming::kPageOwnedSamples) / 2;
    const int64 owned = PageStreaming::kPageOwnedSamples;
    const int64 firstX = sampleX - (static_cast<int64>(address.X) * owned - apron) - kSplatWindow / 2;
    const int64 firstZ = sampleZ - (static_cast<int64>(address.Z) * owned - apron) - kSplatWindow / 2;
    EXPECT_TRUE(firstX >= 0 && firstZ >= 0 && firstX + kSplatWindow <= stride && firstZ + kSplatWindow <= stride);
    std::vector<uint8> window;
    for (int64 z = firstZ; z < firstZ + kSplatWindow; ++z)
        for (int64 x = firstX; x < firstX + kSplatWindow; ++x)
            window.push_back(FieldWeight(texels, static_cast<std::size_t>(z * stride + x), field));
    return window;
}

// A center whose lattice sample is stride sample (65, 80) of its level-0 page, as for kFarCenter, 0.3 m below a
// lattice sample on each axis.
const Mathematics::WorldPosition kNearPageCenter{960.3, 0.0, 79.3};

} // namespace

TEST(TerrainLargePlaneBake, AColorRegionNearTheFarEdgeOfALargePlaneMatchesTheSameRegionNearTheOrigin)
{
    const WindowDifference difference = CompareWindows(TileWindowAround(kNearCenter, SurfaceField::Color),
                                                       TileWindowAround(kFarCenter, SurfaceField::Color));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a colored texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, AGrassRegionNearTheFarEdgeOfALargePlaneMatchesTheSameRegionNearTheOrigin)
{
    const WindowDifference difference = CompareWindows(TileWindowAround(kNearCenter, SurfaceField::Grass),
                                                       TileWindowAround(kFarCenter, SurfaceField::Grass));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a grass texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, AColorRegionNearTheFarEdgeOfAPlaneWhoseCornerIsNotA32BitValueMatchesTheSameRegionNearTheOrigin)
{
    const WindowDifference difference =
        CompareWindows(TileWindowAround(kNearCenter, SurfaceField::Color),
                       TileWindowAround(kFarCenterOnTheOffsetPlane, SurfaceField::Color, kOffsetTerrain));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a colored texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, AGrassRegionNearTheFarEdgeOfAPlaneWhoseCornerIsNotA32BitValueMatchesTheSameRegionNearTheOrigin)
{
    const WindowDifference difference =
        CompareWindows(TileWindowAround(kNearCenter, SurfaceField::Grass),
                       TileWindowAround(kFarCenterOnTheOffsetPlane, SurfaceField::Grass, kOffsetTerrain));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a grass texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, AColorPageNearTheFarEdgeOfALargePlaneMatchesTheSamePageNearTheOrigin)
{
    const WindowDifference difference = CompareWindows(PageWindowAround(kNearPageCenter, SurfaceField::Color),
                                                       PageWindowAround(kFarCenter, SurfaceField::Color));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a colored texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, AGrassPageNearTheFarEdgeOfALargePlaneMatchesTheSamePageNearTheOrigin)
{
    const WindowDifference difference = CompareWindows(PageWindowAround(kNearPageCenter, SurfaceField::Grass),
                                                       PageWindowAround(kFarCenter, SurfaceField::Grass));
    ASSERT_GT(difference.Painted, 1000u);
    EXPECT_LE(difference.Max, 1) << "a grass texel differs by more than one step";
}

TEST(TerrainLargePlaneBake, AColorAndAGrassRegionAcrossTheNearBandEdgeMatchTheirTwinsAtTheOrigin)
{
    // The circle at 16,384.3 m has texels on both sides of the band's edge at 16,384 m; its twin at 0.3 m has texels
    // on both sides of a tile edge too. Each texel stands at the same place in its circle.
    for (const SurfaceField field : {SurfaceField::Color, SurfaceField::Grass})
    {
        const WindowDifference difference =
            CompareWindows(TileWindowAround(Mathematics::WorldPosition{0.3, 0.0, -500.7}, field),
                           TileWindowAround(Mathematics::WorldPosition{16384.3, 0.0, -500.7}, field));
        ASSERT_GT(difference.Painted, 1000u);
        EXPECT_LE(difference.Max, 1) << "a texel at the band's edge differs by more than one step";
    }
}

TEST(TerrainLargePlaneBake, TheColorAndTheGrassInsideTheNearBandOfALargePlaneKeepTheirBytes)
{
    // A color region and a grass region outside the band on X whose falloffs reach into it, and one of each inside it.
    // Tile (527, 511) spans x 15,360 to 16,384 m and the level-0 pages of column 4,223 end at 16,384 m: every texel
    // is in the band. Pinned to the bake of the splat step's head.
    LargePlane plane{};
    AddColor(plane, plane.AddCircle(Mathematics::WorldPosition{16405.3, 0.0, -200.7}, kFlattenRadius, kFlattenFalloff));
    AddGrassRegion(plane, plane.AddCircle(Mathematics::WorldPosition{16390.3, 0.0, -300.7}, 30.0f, kFlattenFalloff));
    AddColor(plane, plane.AddCircle(Mathematics::WorldPosition{15500.3, 0.0, -500.7}, kFlattenRadius, kFlattenFalloff));
    AddGrassRegion(plane,
                   plane.AddCircle(Mathematics::WorldPosition{15600.3, 0.0, -600.7}, kFlattenRadius, kFlattenFalloff));
    BakeResidentTiles(plane, {TileCoord{527, 511}});
    const TerrainTileData& tile = ResidentTile(plane, TileCoord{527, 511});
    ASSERT_TRUE(tile.ColorMap.IsActive());
    ASSERT_TRUE(tile.GrassField.IsActive());
    const int64 pageColumnSample = 4223 * static_cast<int64>(PageStreaming::kPageOwnedSamples);
    PageStreaming::PageAddress address;
    const std::vector<uint8> colorPage =
        BakeSurfacePage(plane, pageColumnSample, LatticeSampleAt(-200.7), SurfaceField::Color, address);
    const std::vector<uint8> grassPage =
        BakeSurfacePage(plane, pageColumnSample, LatticeSampleAt(-300.7), SurfaceField::Grass, address);
    ASSERT_TRUE(std::any_of(colorPage.begin(), colorPage.end(), [](uint8 byte) { return byte != 0u; }))
        << "the edge color region never reached the band";
    ASSERT_TRUE(std::any_of(grassPage.begin(), grassPage.end(), [](uint8 byte) { return byte != 255u; }))
        << "the edge grass region never reached the band";

    uint64 hash = Hashing::Fnv1a64(tile.ColorMap.Pixels.data(), tile.ColorMap.Pixels.size());
    hash = Hashing::Fnv1a64(tile.GrassField.Pixels.data(), tile.GrassField.Pixels.size(), hash);
    hash = Hashing::Fnv1a64(colorPage.data(), colorPage.size(), hash);
    hash = Hashing::Fnv1a64(grassPage.data(), grassPage.size(), hash);
    EXPECT_EQ(hash, 1370441911041366233ull);
}

namespace
{

// The heights of the resident tile `coord` over the block of kBlockSamples a side from lattice sample (firstX, firstZ).
std::vector<float32> ResidentTileBlock(const LargePlane& plane, TileCoord coord, int64 firstX, int64 firstZ)
{
    const TerrainTileData& tile = ResidentTile(plane, coord);
    const int64 interior = kTileSamples - 1u;
    std::vector<float32> heights;
    for (int64 z = firstZ; z < firstZ + kBlockSamples; ++z)
        for (int64 x = firstX; x < firstX + kBlockSamples; ++x)
            heights.push_back(tile.Heightfield().GetSample(static_cast<uint32>(x - coord.X * interior),
                                                           static_cast<uint32>(z - coord.Z * interior)));
    return heights;
}

} // namespace

TEST(TerrainLargePlaneBake, AMoveOfLessThanOne32BitStepOfTheCornerRebakesAResidentTilePastTheNearBand)
{
    // The bake past the band reads the exact corner. A move of 0.01 m leaves the 32-bit corner (a step of 31 mm at
    // 524 km) as it was, so the resident tile must follow the exact corner, as the composed ground does.
    const Mathematics::WorldPosition flatten{520000.3, 0.0, -510000.7};
    LargePlane plane{flatten};
    const TileCoord coord{TileAt(flatten.X), TileAt(flatten.Z)};
    BakeResidentTiles(plane, {coord});
    const int64 firstX = BlockFirst(flatten.X);
    const int64 firstZ = BlockFirst(flatten.Z);
    ASSERT_EQ(ResidentTileBlock(plane, coord, firstX, firstZ),
              plane.ComposeBlock(firstX, firstZ, kBlockSamples, kBlockSamples));

    plane.MoveTerrainTo(Mathematics::WorldPosition{0.01, 0.0, 0.0});
    plane.Update();
    plane.System.WaitForGrassComposeForTests();
    plane.Update();
    const std::vector<float32> composed = plane.ComposeBlock(firstX, firstZ, kBlockSamples, kBlockSamples);
    ASSERT_TRUE(std::any_of(composed.begin(), composed.end(), [](float32 h) { return h > 0.0f; }));
    EXPECT_EQ(ResidentTileBlock(plane, coord, firstX, firstZ), composed) << "the resident tile did not rebake";
}

namespace
{

// The splat, color and grass store keys of `plane`, in that order.
std::vector<uint64> SurfaceStoreKeys(const LargePlane& plane)
{
    std::vector<uint64> keys;
    for (const PageStreaming::PageFieldKind kind : {PageStreaming::PageFieldKind::Splat,
                                                    PageStreaming::PageFieldKind::Color,
                                                    PageStreaming::PageFieldKind::GrassControl})
        keys.push_back(plane.System.SurfaceStoreKey(*plane.Tiled, kind, 0u, plane.Tiled->Config.HeightScale, 0.0f,
                                                    TerrainColorGroundWrite{}));
    return keys;
}

} // namespace

TEST(TerrainLargePlaneBake, AMoveOfLessThanOne32BitStepOfTheCornerChangesTheSurfaceStoreKeysPastTheNearBand)
{
    // The surface pages past the band read the exact corner, so a store made before a move of 0.01 m holds pages of
    // the old corner. The splat, color and grass store keys must take the move.
    const Mathematics::WorldPosition flatten{520000.3, 0.0, -510000.7};
    LargePlane plane{flatten};
    const ECS::EntityHandle region = plane.AddCircle(flatten, kFlattenRadius, kFlattenFalloff);
    AddColor(plane, region);
    AddGrassRegion(plane, region);
    plane.Update();
    const std::vector<uint64> before = SurfaceStoreKeys(plane);
    ASSERT_TRUE(std::none_of(before.begin(), before.end(), [](uint64 key) { return key == 0u; }));

    plane.MoveTerrainTo(Mathematics::WorldPosition{0.01, 0.0, 0.0});
    plane.Update();
    const std::vector<uint64> after = SurfaceStoreKeys(plane);
    EXPECT_NE(after[0], before[0]) << "the splat store key did not take the move";
    EXPECT_NE(after[1], before[1]) << "the color store key did not take the move";
    EXPECT_NE(after[2], before[2]) << "the grass store key did not take the move";
}
