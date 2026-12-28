// Oracle for the terrain brush pick-ray march (ledger cleanup item 2). The legacy marcher
// stepped a fixed 2 m x 500 = 1000 m reach, so strokes on the far half of a large terrain
// silently missed. MarchTerrainSurface clips the ray to the terrain AABB and marches the
// traversed span with a bounded coarse-step + bisection budget, so a far-side hit on a 4 km
// terrain lands (discriminating: the > 1000 m case fails the legacy reach) while cost stays
// bounded regardless of terrain size.

#include "Scene/TerrainPicking.h"

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTPlanetShading.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

#include <gtest/gtest.h>

using GameEngine::Mathematics::Ray3D;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector3F64;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Mathematics::WorldRay;
using GameEngine::Scene::MarchTerrainSurface;
using GameEngine::Scene::RaycastTerrain;
using GameEngine::Scene::SolvePlanetSurfaceHit;
using GameEngine::Scene::TerrainPickHeights;
using GameEngine::Scene::TerrainPickHit;

namespace
{
// A 4 km square terrain footprint centred at the origin, flat at y = 0 (a 1 m AABB Y margin
// mirrors the caller). The flat plane isolates the reach behaviour from height detail.
constexpr float kHalfExtent = 2000.0f;
const Vector3 kAabbMin(-kHalfExtent, -1.0f, -kHalfExtent);
const Vector3 kAabbMax(kHalfExtent, 1.0f, kHalfExtent);

bool FlatSurface(float wx, float wz, float& outY)
{
    if (wx < -kHalfExtent || wx > kHalfExtent || wz < -kHalfExtent || wz > kHalfExtent)
        return false;
    outY = 0.0f;
    return true;
}

Ray3D MakeRay(const Vector3& origin, Vector3 dir)
{
    const float len = dir.Length();
    if (len > 0.0f)
        dir = Vector3(dir.x / len, dir.y / len, dir.z / len);
    Ray3D r;
    r.origin = origin;
    r.direction = dir;
    return r;
}

// MakeRay's ray with its origin as a world position (exact: a float widens).
WorldRay MakeWorldRay(const Vector3& origin, const Vector3& dir)
{
    const Ray3D ray = MakeRay(origin, dir);
    return WorldRay{WorldPosition::FromVector3(ray.origin), ray.direction};
}
} // namespace

// The far-side hit: a shallow descending ray reaches the flat surface about 2 km out, beyond
// 1000 m.
TEST(TerrainPickingRay, FarSideHitBeyond1000Meters)
{
    // From y = 100 descending at dir.y = -0.05 the ray reaches y = 0 at t = 2000 (unit dir).
    const Ray3D ray = MakeRay(Vector3(0.0f, 100.0f, -1950.0f), Vector3(0.0f, -0.05f, 1.0f));

    float t = 0.0f;
    Vector3 pos{};
    ASSERT_TRUE(MarchTerrainSurface(ray, kAabbMin, kAabbMax, 100000.0f, FlatSurface, t, pos));

    // Descending from y = 100 the ray reaches y = 0 at t = 100 / |dir.y| (direction is unit).
    const float expectedT = 100.0f / (-ray.direction.y);
    EXPECT_GT(t, 1000.0f);              // discriminating: the legacy 1000 m march never gets here
    EXPECT_NEAR(t, expectedT, 0.2f);
    EXPECT_NEAR(pos.y, 0.0f, 0.05f);   // lands ON the surface
    EXPECT_GE(pos.x, -kHalfExtent);
    EXPECT_LE(pos.z, kHalfExtent);
}

// A ray whose slab intersection lies entirely behind the origin (pointing up and away) never
// enters the AABB in +t, so the march rejects it for free.
TEST(TerrainPickingRay, RayMissingBoxReturnsFalse)
{
    const Ray3D ray = MakeRay(Vector3(0.0f, 100.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f));

    float t = 0.0f;
    Vector3 pos{};
    EXPECT_FALSE(MarchTerrainSurface(ray, kAabbMin, kAabbMax, 100000.0f, FlatSurface, t, pos));
}

// Straight-down from directly above the centre: hits the flat surface at t = origin.y.
TEST(TerrainPickingRay, VerticalHitOnFlatSurface)
{
    const Ray3D ray = MakeRay(Vector3(0.0f, 250.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));

    float t = 0.0f;
    Vector3 pos{};
    ASSERT_TRUE(MarchTerrainSurface(ray, kAabbMin, kAabbMax, 100000.0f, FlatSurface, t, pos));
    EXPECT_NEAR(t, 250.0f, 0.1f);
    EXPECT_NEAR(pos.y, 0.0f, 0.05f);
}

// tMax caps the search: a hit that lies beyond the cap is not reported (a nearer terrain's
// hit already claimed the range).
TEST(TerrainPickingRay, RespectsTMaxCap)
{
    const Ray3D ray = MakeRay(Vector3(0.0f, 100.0f, -1950.0f), Vector3(0.0f, -0.05f, 1.0f));

    float t = 0.0f;
    Vector3 pos{};
    // The real hit is at ~2000; cap well below it.
    EXPECT_FALSE(MarchTerrainSurface(ray, kAabbMin, kAabbMax, 500.0f, FlatSurface, t, pos));
}

// ---- A vertical ray reads the one height under it ----

namespace
{
// A box 64 m x 64 m wide from -50 m to 450 m. Its ground stands at 20 m + x / 4, with a hole and a spike above
// the box's lid.
constexpr float kReliefHalfExtent = 32.0f;
constexpr float kReliefFloor = -50.0f;
constexpr float kReliefLid = 450.0f;
constexpr float kReliefHoleX = -16.0f;
constexpr float kReliefSpikeX = 16.0f;
const Vector3 kReliefBoxMin(-kReliefHalfExtent, kReliefFloor, -kReliefHalfExtent);
const Vector3 kReliefBoxMax(kReliefHalfExtent, kReliefLid, kReliefHalfExtent);

// The ground of the relief box, which counts the heights read from it.
struct CountedReliefGround
{
    int Samples = 0;

    bool operator()(float x, float z, float& outY)
    {
        ++Samples;
        if (std::abs(x) > kReliefHalfExtent || std::abs(z) > kReliefHalfExtent || x == kReliefHoleX)
            return false;
        outY = x == kReliefSpikeX ? 600.0f : 20.0f + 0.25f * x;
        return true;
    }
};

struct VerticalRayCase
{
    const char* Name;
    float X;
    float Y;
    float DirectionY;
    float MaxDistance;
    bool Hit;
};

constexpr VerticalRayCase kVerticalRayCases[] = {
    {"down onto the ground", 0.0f, 100.0f, -1.0f, 1000.0f, true},
    {"down from above the box", 0.0f, 2000.0f, -1.0f, 10000.0f, true},
    {"down with a direction of length 2", 0.0f, 100.0f, -2.0f, 1000.0f, true},
    {"down from under the ground", 0.0f, 0.0f, -1.0f, 1000.0f, true},
    {"down from under the box", 0.0f, -80.0f, -1.0f, 1000.0f, false},
    {"down onto ground above the box's lid", kReliefSpikeX, 1000.0f, -1.0f, 1000.0f, true},
    {"down onto ground past the distance limit", 0.0f, 100.0f, -1.0f, 79.0f, false},
    {"down on the footprint's edge", kReliefHalfExtent, 100.0f, -1.0f, 1000.0f, true},
    {"down beside the footprint", kReliefHalfExtent + 1.0f, 100.0f, -1.0f, 1000.0f, false},
    {"down into a hole", kReliefHoleX, 100.0f, -1.0f, 1000.0f, false},
    {"up from above the ground", 0.0f, 100.0f, 1.0f, 1000.0f, false},
    {"up from under the ground", 0.0f, 0.0f, 1.0f, 1000.0f, true},
    {"up from under the box", 0.0f, -80.0f, 1.0f, 1000.0f, true},
};
} // namespace

// A vertical ray answers as the march does, from at most one height. The march's answer comes from the same ray
// with a slope of 1e-7 along z, where the ground is level: it stays within 0.2 mm of the vertical one.
TEST(TerrainPickingRay, AVerticalRayAnswersAsTheMarchDoesFromOneHeight)
{
    // The march halves its bracket down to its span over 131,072, and the span is at most the box's height.
    constexpr float kMarchError = (kReliefLid - kReliefFloor) / 131072.0f;
    for (const VerticalRayCase& test : kVerticalRayCases)
    {
        SCOPED_TRACE(test.Name);
        const Vector3 origin(test.X, test.Y, 0.0f);
        CountedReliefGround directGround;
        float directT = 0.0f;
        Vector3 directPos{};
        const bool directHit =
            MarchTerrainSurface(Ray3D{origin, Vector3(0.0f, test.DirectionY, 0.0f)}, kReliefBoxMin, kReliefBoxMax,
                                test.MaxDistance, directGround, directT, directPos);
        CountedReliefGround marchedGround;
        float marchedT = 0.0f;
        Vector3 marchedPos{};
        const bool marchedHit =
            MarchTerrainSurface(Ray3D{origin, Vector3(0.0f, test.DirectionY, 1.0e-7f)}, kReliefBoxMin, kReliefBoxMax,
                                test.MaxDistance, marchedGround, marchedT, marchedPos);

        EXPECT_EQ(marchedHit, test.Hit) << "the march's answer changed: the case is void";
        EXPECT_EQ(directHit, test.Hit);
        EXPECT_LE(directGround.Samples, 1);
        if (!directHit || !marchedHit)
            continue;
        EXPECT_GT(marchedGround.Samples, 1) << "the reference ray did not march: the case is void";
        EXPECT_NEAR(directT, marchedT, kMarchError);
        EXPECT_NEAR(directPos.x, marchedPos.x, kMarchError);
        EXPECT_NEAR(directPos.y, marchedPos.y, kMarchError * std::abs(test.DirectionY));
        EXPECT_NEAR(directPos.z, marchedPos.z, kMarchError);
    }
}

// A ray that leans along X alone is not vertical: it hits the slope where it meets it, not the height under its origin.
TEST(TerrainPickingRay, ARayThatLeansAlongOneAxisHitsTheGroundItMovesOver)
{
    // From (0, 100) the ray meets the ground 20 m + x / 4 where 100 - t = 20 + 0.025 t. The ground under its origin
    // is at t = 80.
    constexpr float kMeetsAt = 80.0f / 1.025f;
    CountedReliefGround ground;
    float t = 0.0f;
    Vector3 pos{};
    ASSERT_TRUE(MarchTerrainSurface(Ray3D{Vector3(0.0f, 100.0f, 0.0f), Vector3(0.1f, -1.0f, 0.0f)}, kReliefBoxMin,
                                    kReliefBoxMax, 1000.0f, ground, t, pos));
    EXPECT_NEAR(t, kMeetsAt, 0.01f);
}

// ---- RaycastTerrain (world-level) domain filtering ----
//
// A spherical (planet) terrain can retain a residual heightfield (e.g. after a live
// planar -> spherical domain switch). The planar march must skip it — otherwise the
// planet is click-pickable as a phantom flat footprint at the entity origin.

namespace
{
using GameEngine::ECS::World;
using GameEngine::TerrainECS::TerrainService;
namespace Components = GameEngine::Components;

// Scoped TerrainService lifetime, mirroring the TerrainZoneStrokeCommandTests fixture
// (re-initialize defensively; always shut down so no state leaks across suites).
struct TerrainServiceScope
{
    TerrainServiceScope()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }
    ~TerrainServiceScope()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
    }
};

constexpr float kTestTerrainSize = 64.0f;
constexpr float kTestHeightScale = 16.0f;

// Entity with a service-backed terrain (real, non-empty heightfield — CreateTerrain
// zero-fills it, i.e. a flat surface at the entity origin) centred at the world origin.
GameEngine::ECS::EntityHandle MakeHeightfieldTerrainEntity(World& world, TerrainService& svc,
                                                           Components::TerrainDomain domain)
{
    const auto config = GameEngine::Terrain::TerrainConfig::FromSamplesPerMeter(
        kTestTerrainSize, kTestTerrainSize, kTestHeightScale, /*samplesPerMeter*/ 1.0f);
    const GameEngine::TerrainECS::TerrainHandle handle = svc.CreateTerrain(config);

    Components::Terrain terrain{};
    terrain.SizeX = kTestTerrainSize;
    terrain.SizeZ = kTestTerrainSize;
    terrain.HeightScale = kTestHeightScale;
    terrain.Domain = domain;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;

    const GameEngine::ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, terrain);
    world.AddComponentImmediate(e, Components::WorldTransform{}); // identity: centred at origin
    return e;
}
} // namespace

// Harness sanity twin: the fabricated state IS planar-pickable when Domain == Planar.
// Without this, the spherical test below could pass vacuously on a broken setup.
TEST(TerrainPickingRay, PlanarTerrainWithHeightfieldIsPickable)
{
    TerrainServiceScope scope;
    World world;
    const auto entity = MakeHeightfieldTerrainEntity(world, TerrainService::Get(),
                                                     Components::TerrainDomain::Planar);

    const WorldRay ray = MakeWorldRay(Vector3(0.0f, 100.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
    TerrainPickHit hit{};
    ASSERT_TRUE(RaycastTerrain(ray, world, 1000.0f, TerrainPickHeights::Finest, hit));
    EXPECT_EQ(hit.Entity, entity);
    EXPECT_NEAR(hit.Point.Y, 0.0f, 0.1f); // flat zero-filled heightfield
}

// ---- Unclamped baked heights: the march slab must follow the real surface ----
//
// TerrainModifierSystem accumulates into a raw heightfield sample reference and never clamps
// (ApplyHeightEffectSample / ApplyHeightModifiers), and TerrainRenderFeature uploads the field
// verbatim as R32_FLOAT — so a HeightOffset volume draws ground BELOW the entity origin and a
// raise draws it ABOVE originY + HeightScale. A Y slab derived from the nominal [0,1] band
// excludes exactly that ground, and the two exclusions fail differently:
//   * below the floor every coarse sample sits above the surface, so the cast reports a silent
//     MISS — the spline conform then keeps the authored altitude and the piece floats;
//   * above the lid the first sample is already under the surface, so the cast brackets at once
//     and reports the LID, short of the ground — the piece is buried.
// Neither is visible downstream: PickResult carries no "clipped" signal.

namespace
{
using GameEngine::TerrainECS::TerrainHandle;

// Fill a service-backed terrain's heightfield with one normalized height and refresh the
// quadtree, mirroring what a modifier bake leaves behind — verbatim, unclamped. Returns the
// world-space Y the filled field describes.
float FillTerrainHeight(World& world, TerrainService& svc,
                        GameEngine::ECS::EntityHandle entity, float normalizedHeight)
{
    const auto* terrain = world.GetComponent<Components::Terrain>(entity);
    const TerrainHandle handle{terrain->TerrainDataHandle, terrain->TerrainDataGeneration};
    auto* data = svc.GetTerrainData(handle);
    float* samples = data->Heightfield.GetMutableSamples();
    const std::size_t count = data->Heightfield.GetSampleCount();
    for (std::size_t i = 0; i < count; ++i)
        samples[i] = normalizedHeight;
    svc.RebuildQuadtree(handle);
    return normalizedHeight * kTestHeightScale;
}
} // namespace

// A lowering volume: the drawn surface sits at -0.25 * 16 = -4 m, three metres under the floor
// the [0,1] assumption allowed (originY - 1). This is the floating-fence case — pre-fix the
// cast returned false and the conform silently kept the authored altitude.
TEST(TerrainPickingRay, PlanarPickFindsGroundLoweredBelowTheEntityOrigin)
{
    TerrainServiceScope scope;
    World world;
    auto& svc = TerrainService::Get();
    const auto entity = MakeHeightfieldTerrainEntity(world, svc, Components::TerrainDomain::Planar);
    const float surfaceY = FillTerrainHeight(world, svc, entity, -0.25f);
    ASSERT_LT(surfaceY, -1.0f) << "fixture must place the surface below the legacy slab floor";

    const WorldRay ray = MakeWorldRay(Vector3(0.0f, 100.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
    TerrainPickHit hit{};
    ASSERT_TRUE(RaycastTerrain(ray, world, 1000.0f, TerrainPickHeights::Finest, hit))
        << "ground lowered below the entity origin reported a silent miss";
    EXPECT_EQ(hit.Entity, entity);
    EXPECT_NEAR(hit.Point.Y, surfaceY, 0.1f);
}

// The mirror: a raise past HeightScale (1.5 * 16 = 24 m, lid was 17 m). This one never missed
// — it answered with the lid — so the assertion that discriminates is the POSITION, not the
// hit flag. That is the buried-path case.
TEST(TerrainPickingRay, PlanarPickFindsGroundRaisedAboveTheHeightScaleCeiling)
{
    TerrainServiceScope scope;
    World world;
    auto& svc = TerrainService::Get();
    const auto entity = MakeHeightfieldTerrainEntity(world, svc, Components::TerrainDomain::Planar);
    const float surfaceY = FillTerrainHeight(world, svc, entity, 1.5f);
    ASSERT_GT(surfaceY, kTestHeightScale + 1.0f)
        << "fixture must place the surface above the legacy slab lid";

    const WorldRay ray = MakeWorldRay(Vector3(0.0f, 100.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
    TerrainPickHit hit{};
    ASSERT_TRUE(RaycastTerrain(ray, world, 1000.0f, TerrainPickHeights::Finest, hit));
    EXPECT_EQ(hit.Entity, entity);
    EXPECT_NEAR(hit.Point.Y, surfaceY, 0.1f)
        << "the cast answered with the slab lid, not the ground the renderer draws";
}

// The scene that reported it: a 200 m terrain, HeightScale 30, entity at y = 0, carrying a
// volume whose HeightOffset is -6 m (-0.2 normalized). Wherever the base noise sits under
// 0.2 the baked sample goes negative and the ground leaves the nominal band. Fixed at the
// reported geometry rather than the tidy constants above, so the regression is pinned to the
// shape of the actual defect.
TEST(TerrainPickingRay, PlanarPickFindsGroundUnderAHeightOffsetVolumeAtSceneScale)
{
    TerrainServiceScope scope;
    World world;
    auto& svc = TerrainService::Get();

    constexpr float kSceneSize = 200.0f;
    constexpr float kSceneHeightScale = 30.0f;
    const auto config = GameEngine::Terrain::TerrainConfig::FromSamplesPerMeter(
        kSceneSize, kSceneSize, kSceneHeightScale, /*samplesPerMeter*/ 2.0f);
    const TerrainHandle handle = svc.CreateTerrain(config);

    Components::Terrain terrain{};
    terrain.SizeX = kSceneSize;
    terrain.SizeZ = kSceneSize;
    terrain.HeightScale = kSceneHeightScale;
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    const GameEngine::ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, terrain);
    world.AddComponentImmediate(entity, Components::WorldTransform{});

    // Base ground at 3 m (0.1 normalized), then the volume's -6 m: -0.1 normalized, y = -3.
    const float bakedNorm = 0.1f + (-6.0f / kSceneHeightScale);
    auto* data = svc.GetTerrainData(handle);
    float* samples = data->Heightfield.GetMutableSamples();
    const std::size_t count = data->Heightfield.GetSampleCount();
    for (std::size_t i = 0; i < count; ++i)
        samples[i] = bakedNorm;
    svc.RebuildQuadtree(handle);
    const float surfaceY = bakedNorm * kSceneHeightScale;

    // The conform ray's own geometry: it starts 100 m above an authored sample at y = 6 and
    // probes 1000 m down (SplineSurfaceConform's kConformRayLift / kConformRayMaxDistance).
    const WorldRay ray = MakeWorldRay(Vector3(10.0f, 6.0f + 100.0f, -20.0f), Vector3(0.0f, -1.0f, 0.0f));
    TerrainPickHit hit{};
    ASSERT_TRUE(RaycastTerrain(ray, world, 1000.0f, TerrainPickHeights::Finest, hit))
        << "the conform ray found no ground under a lowered volume — the reported miss";
    EXPECT_EQ(hit.Entity, entity);
    EXPECT_NEAR(hit.Point.Y, surfaceY, 0.1f);
}

// A vertical pick lands on the height that the terrain answers there, not within a march's step of it: over 2 km
// of relief a march's answer is up to 7.6 mm off.
TEST(TerrainPickingRay, AVerticalPickOverHighReliefLandsOnTheSampledHeight)
{
    TerrainServiceScope scope;
    World world;
    auto& svc = TerrainService::Get();
    const auto entity = MakeHeightfieldTerrainEntity(world, svc, Components::TerrainDomain::Planar);
    const auto* terrain = world.GetComponent<Components::Terrain>(entity);
    const TerrainHandle handle{terrain->TerrainDataHandle, terrain->TerrainDataGeneration};
    constexpr float kPeakY = 2000.0f;
    for (const float groundY : {3.1f, 117.7f, 641.3f, 1290.9f})
    {
        FillTerrainHeight(world, svc, entity, groundY / kTestHeightScale);
        svc.GetTerrainData(handle)->Heightfield.SetSample(0, 0, kPeakY / kTestHeightScale);
        svc.RebuildQuadtree(handle);

        const WorldRay ray = MakeWorldRay(Vector3(10.3f, kPeakY + 500.0f, -20.6f), Vector3(0.0f, -1.0f, 0.0f));
        TerrainPickHit hit{};
        ASSERT_TRUE(RaycastTerrain(ray, world, 10000.0f, TerrainPickHeights::Finest, hit));
        EXPECT_NEAR(hit.Point.Y, groundY, 0.0005);
    }
}

// ---- A pick far from the world origin ----

namespace
{
// A plane 327,680 m along X and 80 m along Z with 40 m texels, and a zigzag of slope 1 along X:
// sample i has height (i mod 2) x 40 m, so a sample point that rounds reads another height.
constexpr GameEngine::uint32 kSlopeSamplesX = 8193u;
constexpr GameEngine::uint32 kSlopeSamplesZ = 3u;
constexpr float kSlopeTexel = 40.0f;
constexpr float kSlopeSizeX = kSlopeTexel * static_cast<float>(kSlopeSamplesX - 1u);
constexpr float kSlopeSizeZ = kSlopeTexel * static_cast<float>(kSlopeSamplesZ - 1u);

// The tolerance of a pick far from the world origin: 1 mm.
constexpr double kFarPickTolerance = 0.001;

// The tolerance of a far pick's normal, per component.
constexpr double kFarNormalTolerance = 1e-5;

// Asserts that two offsets agree within kFarPickTolerance on each axis.
void ExpectNearOffset(const Vector3F64& actual, const Vector3F64& expected, const char* what)
{
    EXPECT_NEAR(actual.X, expected.X, kFarPickTolerance) << what;
    EXPECT_NEAR(actual.Y, expected.Y, kFarPickTolerance) << what;
    EXPECT_NEAR(actual.Z, expected.Z, kFarPickTolerance) << what;
}

// The slope as a planar terrain with its minimum corner at `corner` (its Y is not read). The footprint
// is centered on the transform.
GameEngine::ECS::EntityHandle MakeSlopeTerrainEntity(World& world, TerrainService& svc, const WorldPosition& corner)
{
    const TerrainHandle handle = svc.CreateTerrain(GameEngine::Terrain::TerrainConfig::FromSamplesPerMeter(
        kTestTerrainSize, kTestTerrainSize, kSlopeTexel, /*samplesPerMeter*/ 1.0f));
    auto* data = svc.GetTerrainData(handle);
    data->Heightfield = GameEngine::Terrain::HeightfieldData(kSlopeSamplesX, kSlopeSamplesZ);
    for (GameEngine::uint32 z = 0; z < kSlopeSamplesZ; ++z)
        for (GameEngine::uint32 x = 0; x < kSlopeSamplesX; ++x)
            data->Heightfield.SetSample(x, z, static_cast<float>(x % 2u));
    svc.RebuildQuadtree(handle);

    Components::Terrain terrain{};
    terrain.SizeX = kSlopeSizeX;
    terrain.SizeZ = kSlopeSizeZ;
    terrain.HeightScale = kSlopeTexel;
    terrain.SamplesPerMeter = 1.0f / kSlopeTexel;
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;

    Components::WorldTransform transform{};
    transform.Position.X = corner.X + 0.5 * static_cast<double>(kSlopeSizeX);
    transform.Position.Z = corner.Z + 0.5 * static_cast<double>(kSlopeSizeZ);

    const GameEngine::ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, terrain);
    world.AddComponentImmediate(entity, transform);
    return entity;
}
} // namespace

// The same pick on a slope, 300 km from the terrain's corner, with the terrain placed once so that the
// pick is 300 km from the world origin and once so that it is at the world origin. Both land on the
// exact hit with the exact normal, so they land on the same point of the terrain.
TEST(TerrainPickingRay, APickOnASlope300KilometersFromTheCornerLandsWhereItLandsAtTheOrigin)
{
    // The ray, relative to the terrain's corner, comes down on the face that rises from x = 300,000 m
    // (texel 7,500), where the height is x - 300,000 m. The exact hit lies between two 32-bit values
    // 300 km out.
    const Vector3F64 rayFromCorner(300005.34375, 30.0416259765625, 40.5);
    constexpr double kFaceStartX = 300000.0;
    const Vector3 direction(0.48f, -0.8f, 0.36f);
    const double exactDistance = (rayFromCorner.Y - (rayFromCorner.X - kFaceStartX)) /
                                 (static_cast<double>(direction.x) - static_cast<double>(direction.y));
    const Vector3F64 exactFromCorner(rayFromCorner.X + static_cast<double>(direction.x) * exactDistance,
                                     rayFromCorner.Y + static_cast<double>(direction.y) * exactDistance,
                                     rayFromCorner.Z + static_cast<double>(direction.z) * exactDistance);
    // The normal's taps lie 20 m to each side of the hit (the widest tap of the pick): along X on this
    // face and on the face that falls to x = 300,000 m, along Z on flat ground.
    constexpr double kTapStep = 20.0;
    const double heightPlusX = exactFromCorner.X + kTapStep - kFaceStartX;
    const double heightMinusX = kFaceStartX - (exactFromCorner.X - kTapStep);
    const Vector3F64 exactNormal = Vector3F64((heightMinusX - heightPlusX) / (2.0 * kTapStep), 1.0, 0.0).Normalize();

    struct Placement
    {
        const char* Name;
        WorldPosition Corner;
    };
    const Placement placements[] = {{"300 km from the world origin", WorldPosition{0.0, 0.0, 300000.0}},
                                    {"at the world origin", WorldPosition{-300000.0, 0.0, -40.0}}};
    Vector3F64 hitsFromCorner[2];
    for (int arm = 0; arm < 2; ++arm)
    {
        const Placement& placement = placements[arm];
        TerrainServiceScope scope;
        World world;
        const auto entity = MakeSlopeTerrainEntity(world, TerrainService::Get(), placement.Corner);

        const WorldRay ray{WorldPosition{placement.Corner.X + rayFromCorner.X, rayFromCorner.Y,
                                         placement.Corner.Z + rayFromCorner.Z},
                           direction};
        TerrainPickHit hit{};
        ASSERT_TRUE(RaycastTerrain(ray, world, 1000.0f, TerrainPickHeights::Finest, hit)) << placement.Name;
        EXPECT_EQ(hit.Entity, entity) << placement.Name;
        hitsFromCorner[arm] = hit.Point.ExactOffsetFrom(placement.Corner);
        ExpectNearOffset(hitsFromCorner[arm], exactFromCorner, placement.Name);
        EXPECT_NEAR(hit.Distance, exactDistance, kFarPickTolerance) << placement.Name;
        EXPECT_NEAR(hit.WorldNormal.x, exactNormal.X, kFarNormalTolerance) << placement.Name;
        EXPECT_NEAR(hit.WorldNormal.y, exactNormal.Y, kFarNormalTolerance) << placement.Name;
        EXPECT_NEAR(hit.WorldNormal.z, exactNormal.Z, kFarNormalTolerance) << placement.Name;
    }
    ExpectNearOffset(hitsFromCorner[0], hitsFromCorner[1], "the two placements");
}

// The discriminating case: identical state except Domain == Spherical must NOT return a
// planar pick hit. Pre-guard, the residual heightfield produced a phantom hit at t = 100.
TEST(TerrainPickingRay, SphericalTerrainWithResidualHeightfieldIsNotPlanarPicked)
{
    TerrainServiceScope scope;
    World world;
    MakeHeightfieldTerrainEntity(world, TerrainService::Get(),
                                 Components::TerrainDomain::Spherical);

    const WorldRay ray = MakeWorldRay(Vector3(0.0f, 100.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
    TerrainPickHit hit{};
    EXPECT_FALSE(RaycastTerrain(ray, world, 1000.0f, TerrainPickHeights::Finest, hit))
        << "spherical terrain's residual heightfield must not be planar-pickable";
}

// The anti-phantom guard, made positive: the residual footprint is placed 5 km up so the
// planar march and the planet sphere answer at unmistakably different places. Only the
// footprint answer is forbidden — whatever the sphere path returns is fine.
TEST(TerrainPickingRay, SphericalTerrainNeverReportsItsResidualFootprintPosition)
{
    TerrainServiceScope scope;
    World world;
    constexpr float kFootprintY = 5000.0f;

    const auto config = GameEngine::Terrain::TerrainConfig::FromSamplesPerMeter(
        kTestTerrainSize, kTestTerrainSize, kTestHeightScale, /*samplesPerMeter*/ 1.0f);
    const GameEngine::TerrainECS::TerrainHandle handle =
        TerrainService::Get().CreateTerrain(config);

    Components::Terrain terrain{};
    terrain.SizeX = kTestTerrainSize;
    terrain.SizeZ = kTestTerrainSize;
    terrain.HeightScale = kTestHeightScale;
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;

    Components::WorldTransform xf{}; // identity, then lifted on Y
    xf.Position.Y = kFootprintY;

    const GameEngine::ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, terrain);
    world.AddComponentImmediate(e, xf);

    const WorldRay ray = MakeWorldRay(Vector3(0.0f, kFootprintY + 100.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
    TerrainPickHit hit{};
    const bool anyHit = RaycastTerrain(ray, world, 100000.0f, TerrainPickHeights::Finest, hit);
    EXPECT_FALSE(anyHit && std::abs(hit.Point.Y - kFootprintY) < 1.0f)
        << "the flat footprint of a spherical terrain is not drawn, so it is not a pick target";
}

// ---- SolvePlanetSurfaceHit: the pick lands on the DISPLACED surface ----
//
// The analytic ray/sphere root sits on the reference sphere, which ignores relief. These lock
// the refinement onto a displaced surface: the closed-form relief at the shipped tuning, a
// signed height with valleys below the reference radius and peaks above it.

namespace
{
constexpr float kTestPlanetRadius = 2000.0f;
constexpr float kTestReliefAmplitude = 60.0f;
constexpr float kTestReliefFrequency = 6.0f;
constexpr uint32_t kTestReliefOctaves = 4u;

// The test planet's height in meters above kTestPlanetRadius in direction (dx, dy, dz), not unit.
float ClosedFormHeight(float dx, float dy, float dz)
{
    const Vector3 unit = Vector3(dx, dy, dz).Normalize();
    return GameEngine::CBTTerrain::PlanetRelief(unit.x, unit.y, unit.z, kTestReliefAmplitude, kTestReliefFrequency,
                                                kTestReliefOctaves);
}

// SolvePlanetSurfaceHit of a 32-bit ray from the planet's center, with the hit rounded to 32 bits for the checks.
template <typename HeightFn>
bool SolveFromCenter(const Ray3D& ray, float radius, float tMax, HeightFn&& heightAboveRadius, float& outT,
                     Vector3& outPos, Vector3& outNormal)
{
    Vector3F64 offset;
    if (!SolvePlanetSurfaceHit(Vector3F64(ray.origin), ray.direction, radius, tMax, heightAboveRadius, outT, offset,
                               outNormal))
        return false;
    outPos = Vector3(offset);
    return true;
}

// A direction whose relief is far from zero, so "landed on the base sphere" and "landed on
// the displaced surface" are separated by tens of metres rather than by rounding.
Vector3 DirectionWithStrongRelief(float& outHeight)
{
    Vector3 best(0.0f, 1.0f, 0.0f);
    outHeight = 0.0f;
    constexpr int kSteps = 24;
    for (int i = 0; i < kSteps; ++i)
    {
        for (int j = 0; j < kSteps; ++j)
        {
            const float theta = 3.14159265f * (static_cast<float>(i) + 0.5f) / kSteps;
            const float phi = 6.2831853f * static_cast<float>(j) / kSteps;
            const Vector3 dir(std::sin(theta) * std::cos(phi), std::cos(theta),
                              std::sin(theta) * std::sin(phi));
            const float h = ClosedFormHeight(dir.x, dir.y, dir.z);
            if (std::abs(h) > std::abs(outHeight))
            {
                outHeight = h;
                best = dir;
            }
        }
    }
    return best;
}
} // namespace

// The discriminating test for the requirement "picks hit the displaced surface": a ray fired
// straight at the planet centre along a direction with strong relief must land at radius +
// relief, not at radius.
TEST(TerrainPickingRay, PlanetHitLandsOnDisplacedSurfaceNotTheReferenceSphere)
{

    float relief = 0.0f;
    const Vector3 dir = DirectionWithStrongRelief(relief);
    ASSERT_GT(std::abs(relief), 10.0f) << "sampling found no relief to discriminate against";

    // Fire inward along -dir from well outside the planet.
    const Vector3 origin(dir.x * kTestPlanetRadius * 3.0f, dir.y * kTestPlanetRadius * 3.0f,
                         dir.z * kTestPlanetRadius * 3.0f);
    const Ray3D ray = MakeRay(origin, Vector3(-dir.x, -dir.y, -dir.z));

    float t = 0.0f;
    Vector3 pos{}, normal{};
    ASSERT_TRUE(SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, ClosedFormHeight, t, pos, normal));

    const float hitRadius = pos.Length();
    EXPECT_NEAR(hitRadius, kTestPlanetRadius + relief, 0.5f);
    // Discriminating: the base-sphere answer is wrong by the whole relief.
    EXPECT_GT(std::abs(hitRadius - kTestPlanetRadius), 10.0f);
    // The outward normal is radial.
    EXPECT_NEAR(Vector3::Dot(normal, dir), 1.0f, 1e-3f);
    // t is in the ray's own units (the ray is unit-length here).
    EXPECT_NEAR(t, kTestPlanetRadius * 3.0f - hitRadius, 0.5f);
}

// A 2 km planet whose entity stands at (8192, 0, -4096): a pick from 6 km out along each axis and along a slanted ray
// lands on the sphere about the entity within 1 mm.
TEST(TerrainPickingRay, APickOnAPlanetAwayFromTheOriginLandsOnTheSphereAboutItsEntity)
{
    using GameEngine::Scene::SolvePlanetWorldHit;
    const WorldPosition center{8192.0, 0.0, -4096.0};
    const auto noRelief = [](float, float, float) { return 0.0f; };
    const Vector3 directions[] = {Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, -1.0f),
                                  Vector3(-0.48f, 0.6f, 0.64f)};
    for (const Vector3& direction : directions)
    {
        const Vector3 outward = direction.Normalize();
        const WorldRay ray{center + outward * (kTestPlanetRadius * 3.0f), outward * -1.0f};
        float t = 0.0f;
        WorldPosition hit{};
        Vector3 normal{};
        ASSERT_TRUE(SolvePlanetWorldHit(ray, center, kTestPlanetRadius, 100000.0f, noRelief, t, hit, normal));
        const Vector3F64 fromCenter = hit.ExactOffsetFrom(center);
        EXPECT_NEAR(fromCenter.Length(), kTestPlanetRadius, 1.0e-3);
        EXPECT_NEAR(fromCenter.X, outward.x * kTestPlanetRadius, 1.0e-3);
        EXPECT_NEAR(fromCenter.Y, outward.y * kTestPlanetRadius, 1.0e-3);
        EXPECT_NEAR(fromCenter.Z, outward.z * kTestPlanetRadius, 1.0e-3);
        EXPECT_NEAR(Vector3::Dot(normal, outward), 1.0f, 1e-5f);
    }
}

// A planet at the world origin keeps the pick's bits: the solve about a center of 0 gives the t, the point and
// the normal that the solve from the ray's origin gives, with no center term.
TEST(TerrainPickingRay, APickOnAPlanetAtTheOriginKeepsItsBits)
{
    using GameEngine::Scene::SolvePlanetWorldHit;
    const auto bits = [](double value) { return std::bit_cast<uint64_t>(value); };
    uint32_t hits = 0u;
    for (int rayIndex = 0; rayIndex < 24; ++rayIndex)
    {
        const float angle = 0.2618f * static_cast<float>(rayIndex);
        const Vector3 origin(std::cos(angle) * 5300.25f, 1700.5f + 40.0f * static_cast<float>(rayIndex),
                             std::sin(angle) * 4900.75f);
        const WorldRay ray = MakeWorldRay(origin, Vector3(0.1f, -0.2f, 0.05f) - origin * (1.0f / 3000.0f));
        float tBefore = 0.0f;
        Vector3F64 posBefore{};
        Vector3 normalBefore{};
        const bool before = SolvePlanetSurfaceHit(Vector3F64(ray.Origin.X, ray.Origin.Y, ray.Origin.Z), ray.Direction,
                                                  kTestPlanetRadius, 100000.0f, ClosedFormHeight, tBefore, posBefore,
                                                  normalBefore);
        float tAfter = 0.0f;
        WorldPosition posAfter{};
        Vector3 normalAfter{};
        const bool after = SolvePlanetWorldHit(ray, WorldPosition{}, kTestPlanetRadius, 100000.0f, ClosedFormHeight,
                                               tAfter, posAfter, normalAfter);
        ASSERT_EQ(after, before) << "ray " << rayIndex;
        if (!before)
            continue;
        ++hits;
        const WorldPosition expected = WorldPosition{} + posBefore;
        EXPECT_EQ(std::bit_cast<uint32_t>(tAfter), std::bit_cast<uint32_t>(tBefore)) << "ray " << rayIndex;
        EXPECT_TRUE(bits(posAfter.X) == bits(expected.X) && bits(posAfter.Y) == bits(expected.Y) &&
                    bits(posAfter.Z) == bits(expected.Z))
            << "ray " << rayIndex;
        EXPECT_TRUE(normalAfter.x == normalBefore.x && normalAfter.y == normalBefore.y &&
                    normalAfter.z == normalBefore.z)
            << "ray " << rayIndex;
    }
    EXPECT_GT(hits, 12u);
}

// A ray from 10 m above the ground of a 600 km and an Earth-radius planet, each about 1e9 m from the world origin, hits
// within 1 mm of the analytic ground: down and 45 degrees down, over ground above the reference radius (the seed and
// its refinement) and below it (the chord march), with no reach, as the default pick and the brush cast.
TEST(TerrainPickingRay, APickFrom10MetersAboveTheGroundOfAFarLargePlanetLandsWithin1MillimeterOfTheGround)
{
    using GameEngine::Scene::SolvePlanetWorldHit;
    constexpr double kAltitude = 10.0;
    const WorldPosition center{1.0e9, -3.0e8, 2.5e8};
    const float radii[] = {600000.0f, 6371000.0f};
    const float groundHeights[] = {37.5f, -40.0f};
    const Vector3 ups[] = {Vector3(1.0f, 1.0f, 1.0f).Normalize(), Vector3(0.0f, 1.0f, 0.0f),
                           Vector3(-0.48f, 0.6f, 0.64f).Normalize()};
    for (const float radius : radii)
        for (const float height : groundHeights)
            for (const Vector3& up : ups)
                for (int look = 0; look < 2; ++look)
                {
                    SCOPED_TRACE(testing::Message() << "radius " << radius << ", ground " << height << ", up ("
                                                    << up.x << ", " << up.y << ", " << up.z << "), look " << look);
                    const double ground = static_cast<double>(radius) + height;
                    const Vector3F64 eye = Vector3F64(up).Normalize() * (ground + kAltitude);
                    const Vector3 direction =
                        look == 0 ? up * -1.0f : (GameEngine::CBTTerrain::AnyTangent(up) - up).Normalize();
                    // The analytic hit of the ray's own direction: |eye + t unit| = ground, with
                    // |eye|^2 - ground^2 written as altitude x (2 ground + altitude).
                    const Vector3F64 unit = Vector3F64(direction).Normalize();
                    const double b = Vector3F64::Dot(eye, unit);
                    const double tUnit = -b - std::sqrt(b * b - kAltitude * (2.0 * ground + kAltitude));
                    const Vector3F64 expected = eye + unit * tUnit;

                    const auto groundHeight = [height](float, float, float) { return height; };
                    float t = 0.0f;
                    WorldPosition hit{};
                    Vector3 normal{};
                    ASSERT_TRUE(SolvePlanetWorldHit(WorldRay{center + eye, direction}, center, radius,
                                                    std::numeric_limits<float>::infinity(), groundHeight, t, hit,
                                                    normal));
                    const Vector3F64 offset = hit.ExactOffsetFrom(center);
                    EXPECT_NEAR(offset.Length(), ground, 1.0e-3);
                    EXPECT_NEAR((offset - expected).Length(), 0.0, 1.0e-3);
                    EXPECT_NEAR(t, tUnit / Vector3F64(direction).Length(), 1.0e-3);
                }
}

// A ray aimed past the planet reports no hit rather than a point in empty space.
TEST(TerrainPickingRay, PlanetSolveMissesWhenTheRayClearsTheSphere)
{
    // Offset the origin far to the side and fire parallel to the planet's "vertical".
    const Ray3D ray = MakeRay(Vector3(kTestPlanetRadius * 4.0f, kTestPlanetRadius * 4.0f, 0.0f),
                              Vector3(0.0f, -1.0f, 0.0f));
    float t = 0.0f;
    Vector3 pos{}, normal{};
    EXPECT_FALSE(SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, ClosedFormHeight, t, pos, normal));
}

// tMax caps the planet solve the same way it caps the planar march, so a mesh in front of
// the planet still wins the pick.
TEST(TerrainPickingRay, PlanetSolveRespectsTMaxCap)
{
    auto heightFn = &ClosedFormHeight;

    const Ray3D ray = MakeRay(Vector3(0.0f, kTestPlanetRadius * 3.0f, 0.0f),
                              Vector3(0.0f, -1.0f, 0.0f));
    float t = 0.0f;
    Vector3 pos{}, normal{};
    ASSERT_TRUE(SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, heightFn, t, pos, normal));
    ASSERT_GT(t, 1000.0f);

    float cappedT = 0.0f;
    EXPECT_FALSE(SolveFromCenter(ray, kTestPlanetRadius, t * 0.5f, heightFn, cappedT, pos,
                                 normal));
}

// t is reported in the caller's ray parameter units, not in unit-direction units — the same
// contract MarchTerrainSurface documents, so RaycastTerrain can compare the two domains'
// hits against one `bestT`.
TEST(TerrainPickingRay, PlanetSolveReportsTInTheRaysOwnUnits)
{
    auto heightFn = &ClosedFormHeight;

    Ray3D unitRay;
    unitRay.origin = Vector3(0.0f, kTestPlanetRadius * 3.0f, 0.0f);
    unitRay.direction = Vector3(0.0f, -1.0f, 0.0f);

    Ray3D scaledRay = unitRay;
    scaledRay.direction = Vector3(0.0f, -4.0f, 0.0f); // same ray, direction scaled 4x

    float tUnit = 0.0f, tScaled = 0.0f;
    Vector3 posUnit{}, posScaled{}, normal{};
    ASSERT_TRUE(SolveFromCenter(unitRay, kTestPlanetRadius, 100000.0f, heightFn, tUnit,
                                posUnit, normal));
    ASSERT_TRUE(SolveFromCenter(scaledRay, kTestPlanetRadius, 100000.0f, heightFn, tScaled,
                                posScaled, normal));

    EXPECT_NEAR(tScaled, tUnit * 0.25f, 1e-3f);
    EXPECT_NEAR(posScaled.y, posUnit.y, 1e-2f);
}

// ---- SolvePlanetSurfaceHit with the ray origin INSIDE the reference sphere ----
//
// PlanetRelief is signed — its base noise spans [-1.5, 1.5] of the amplitude — so the ground
// the renderer draws dips below the reference sphere across every valley. A camera flying low
// over one is therefore inside that sphere, and the analytic ray/sphere solve has no near root
// there at all: its only non-negative root is where the ray leaves the sphere on the FAR side
// of the planet. That is the ordinary pose for a camera near the surface, not an edge case.

namespace
{
// The direction of the deepest valley on the tuned planet, sampled through the production
// height evaluator so the test cannot disagree with the renderer about where the ground is.
Vector3 DeepestValleyDirection(float& outHeight)
{
    Vector3 best(0.0f, 1.0f, 0.0f);
    outHeight = 0.0f;
    constexpr int kSteps = 96;
    for (int i = 0; i < kSteps; ++i)
    {
        for (int j = 0; j < kSteps; ++j)
        {
            const float theta = 3.14159265f * (static_cast<float>(i) + 0.5f) / kSteps;
            const float phi = 6.2831853f * static_cast<float>(j) / kSteps;
            const Vector3 dir(std::sin(theta) * std::cos(phi), std::cos(theta),
                              std::sin(theta) * std::sin(phi));
            const float h = ClosedFormHeight(dir.x, dir.y, dir.z);
            if (h < outHeight)
            {
                outHeight = h;
                best = dir;
            }
        }
    }
    return best;
}

// The direction of the highest peak — the sibling pose that sits OUTSIDE the reference sphere.
Vector3 HighestPeakDirection(float& outHeight)
{
    Vector3 best(0.0f, 1.0f, 0.0f);
    outHeight = 0.0f;
    constexpr int kSteps = 96;
    for (int i = 0; i < kSteps; ++i)
    {
        for (int j = 0; j < kSteps; ++j)
        {
            const float theta = 3.14159265f * (static_cast<float>(i) + 0.5f) / kSteps;
            const float phi = 6.2831853f * static_cast<float>(j) / kSteps;
            const Vector3 dir(std::sin(theta) * std::cos(phi), std::cos(theta),
                              std::sin(theta) * std::sin(phi));
            const float h = ClosedFormHeight(dir.x, dir.y, dir.z);
            if (h > outHeight)
            {
                outHeight = h;
                best = dir;
            }
        }
    }
    return best;
}

// A unit vector tangent to `up` — the local "east" a camera looks along toward the horizon.
Vector3 TangentTo(const Vector3& up)
{
    const Vector3 seed =
        (std::abs(up.z) < 0.9f) ? Vector3(0.0f, 0.0f, 1.0f) : Vector3(1.0f, 0.0f, 0.0f);
    return Vector3(up.y * seed.z - up.z * seed.y, up.z * seed.x - up.x * seed.z,
                   up.x * seed.y - up.y * seed.x)
        .Normalize();
}
} // namespace

// The discriminating case: a camera 25 m over a valley floor, looking 45 degrees down at the
// ground just ahead. The hit must be that ground. The far-root answer is ~2.8 km away on the
// opposite hemisphere, so both the distance and the hemisphere checks separate them.
TEST(TerrainPickingRay, PlanetPickFromInsideTheReferenceSphereHitsTheGroundAhead)
{
    auto heightFn = &ClosedFormHeight;

    float valleyH = 0.0f;
    const Vector3 up = DeepestValleyDirection(valleyH);
    ASSERT_LT(valleyH, -30.0f) << "no valley below the reference sphere to fly into";

    const float camRadius = kTestPlanetRadius + valleyH + 25.0f;
    ASSERT_LT(camRadius, kTestPlanetRadius) << "camera is not inside the reference sphere";
    const Vector3 origin(up.x * camRadius, up.y * camRadius, up.z * camRadius);

    const Vector3 east = TangentTo(up);
    const Ray3D ray = MakeRay(origin, Vector3(east.x - up.x, east.y - up.y, east.z - up.z));

    float t = 0.0f;
    Vector3 pos{}, normal{};
    ASSERT_TRUE(SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, heightFn, t, pos, normal));

    EXPECT_GT(Vector3::Dot(pos.Normalize(), up), 0.99f)
        << "pick landed on the far hemisphere instead of on the ground in front of the camera";
    EXPECT_LT(t, 500.0f) << "the ground 25 m below a 45-degree look is ~35 m out, not " << t;
    // Surface membership. True of the far-root answer as well, so it is the other half of the
    // requirement rather than the discriminator: the hit must be ON the drawn ground.
    EXPECT_NEAR(pos.Length(), kTestPlanetRadius + heightFn(pos.x, pos.y, pos.z), 0.5f);
}

// The same pose looking straight down, where the answer is exact: the surface direction never
// changes along the ray, so the hit is at the camera's altitude above the valley floor. This
// is a precision lock, NOT a discriminator — a radial ray is the one case the far-root seed
// recovers from on its own, because RefinePlanetHit re-solves each step and its own near-root
// preference walks the answer back through the planet centre onto the near side.
TEST(TerrainPickingRay, PlanetPickFromInsideTheReferenceSphereLandsAtTheCameraAltitude)
{
    auto heightFn = &ClosedFormHeight;

    float valleyH = 0.0f;
    const Vector3 up = DeepestValleyDirection(valleyH);
    ASSERT_LT(valleyH, -30.0f);

    constexpr float kAltitude = 40.0f;
    const float camRadius = kTestPlanetRadius + valleyH + kAltitude;
    ASSERT_LT(camRadius, kTestPlanetRadius);
    const Vector3 origin(up.x * camRadius, up.y * camRadius, up.z * camRadius);
    const Ray3D ray = MakeRay(origin, Vector3(-up.x, -up.y, -up.z));

    float t = 0.0f;
    Vector3 pos{}, normal{};
    ASSERT_TRUE(SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, heightFn, t, pos, normal));

    EXPECT_NEAR(t, kAltitude, 0.05f);
    EXPECT_NEAR(pos.Length(), kTestPlanetRadius + valleyH, 0.05f);
    EXPECT_GT(Vector3::Dot(normal, up), 0.9999f);
}

// A camera under the ground has no surface in front of it. Answering with the reference
// sphere's far root would put the pick on the opposite hemisphere.
TEST(TerrainPickingRay, PlanetSolveReportsNothingFromUnderTheSurface)
{
    auto heightFn = &ClosedFormHeight;

    float valleyH = 0.0f;
    const Vector3 up = DeepestValleyDirection(valleyH);
    ASSERT_LT(valleyH, -30.0f);

    const float camRadius = kTestPlanetRadius + valleyH - 20.0f;
    const Vector3 origin(up.x * camRadius, up.y * camRadius, up.z * camRadius);
    const Ray3D ray = MakeRay(origin, Vector3(-up.x, -up.y, -up.z));

    float t = 0.0f;
    Vector3 pos{}, normal{};
    EXPECT_FALSE(SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, heightFn, t, pos, normal));
}

// Control for the split: the mirror-image pose OUTSIDE the reference sphere — a camera the
// same 25 m over the highest peak, looking 45 degrees down — keeps answering with the ground
// in front of it. This is the analytic-seed path and must be untouched by the chord march.
TEST(TerrainPickingRay, PlanetPickFromOverAPeakStillHitsTheGroundAhead)
{
    auto heightFn = &ClosedFormHeight;

    float peakH = 0.0f;
    const Vector3 up = HighestPeakDirection(peakH);
    ASSERT_GT(peakH, 30.0f) << "no peak above the reference sphere to fly over";

    const float camRadius = kTestPlanetRadius + peakH + 25.0f;
    ASSERT_GT(camRadius, kTestPlanetRadius) << "camera is not outside the reference sphere";
    const Vector3 origin(up.x * camRadius, up.y * camRadius, up.z * camRadius);

    const Vector3 east = TangentTo(up);
    const Ray3D ray = MakeRay(origin, Vector3(east.x - up.x, east.y - up.y, east.z - up.z));

    float t = 0.0f;
    Vector3 pos{}, normal{};
    ASSERT_TRUE(SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, heightFn, t, pos, normal));
    EXPECT_GT(Vector3::Dot(pos.Normalize(), up), 0.99f);
    EXPECT_LT(t, 1000.0f);
}

// ---- The OUTSIDE branch: one analytic re-solve seeded on the reference sphere ----
//
// Outside the reference sphere the solve seeds RefinePlanetHit with the analytic entry point on
// that sphere and evaluates the height there. Each refinement iteration takes the near root of
// the sphere of radius + h(current point), so it follows the drawn ground only while that
// corrected sphere is still reachable. Over ground that dips below the reference radius the
// corrected sphere is the SMALLER one, and a shallow ray can miss it entirely: the discriminant
// goes negative on the first iteration, the loop breaks, and the seed is returned unchanged. The
// pick is then a hit reported ON the reference sphere, short of the drawn ground — a wrong
// answer, not a miss.
//
// These two pin the measured magnitude against a dense march of the drawn surface, so the size
// of the error is a fact the next lane inherits rather than a claim it has to re-derive. Both go
// red when the outside branch is fixed: replace the pins with the corrected behaviour, never
// loosen them.

namespace
{
// The relief envelope in metres. PlanetRelief normalizes its octave sum, so |height| <=
// kReliefEnvelope * amplitude for any octave count, and radius + this bounds every point the
// renderer can draw.
float ReliefEnvelope()
{
    return GameEngine::CBTTerrain::kReliefEnvelope * kTestReliefAmplitude;
}

// Independent first-crossing oracle for the DISPLACED surface. The search is clipped to the
// envelope shell (radius + ReliefEnvelope) that bounds all drawn ground, then coarse-stepped and
// bisected on the signed gap |p| - (radius + h(p)). The shell clip is what makes it an oracle
// for near-limb rays: the coarse step shrinks with the traversed chord, so a grazing ray is
// sampled finely exactly where the production solve is coarsest.
bool OracleFirstGroundHit(const Vector3& o, const Vector3& d,
                          float radius, float& outT)
{
    const float shell = radius + ReliefEnvelope();
    const float b = Vector3::Dot(o, d);
    const float c = Vector3::Dot(o, o) - shell * shell;
    const float disc = b * b - c;
    if (disc < 0.0f)
        return false; // never reaches anything the renderer can draw
    const float sq = std::sqrt(disc);
    const float tEnter = std::max(-b - sq, 0.0f);
    const float tExit = -b + sq;
    if (!(tExit > tEnter))
        return false;

    auto gap = [&](float t) {
        const Vector3 p(o.x + d.x * t, o.y + d.y * t, o.z + d.z * t);
        return p.Length() - (radius + ClosedFormHeight(p.x, p.y, p.z));
    };
    if (gap(tEnter) <= 0.0f)
        return false; // already at or under the ground: no surface ahead

    constexpr int kOracleSteps = 2048;
    constexpr int kOracleBisections = 30;
    const float step = (tExit - tEnter) / static_cast<float>(kOracleSteps);
    float loT = tEnter;
    for (int i = 1; i <= kOracleSteps; ++i)
    {
        const float t = tEnter + step * static_cast<float>(i);
        if (gap(t) > 0.0f)
        {
            loT = t;
            continue;
        }
        float hiT = t;
        for (int r = 0; r < kOracleBisections; ++r)
        {
            const float mid = (loT + hiT) * 0.5f;
            if (gap(mid) > 0.0f)
                loT = mid;
            else
                hiT = mid;
        }
        outT = (loT + hiT) * 0.5f;
        return true;
    }
    return false;
}
} // namespace

// A camera half a metre above the reference sphere, over a valley floor 56.11 m below it,
// looking 10 degrees down. The drawn ground is 339.60 m ahead; the pick answers 2.89 m — the
// entry point on the reference sphere, 336.71 m short — and reports it as a hit.
TEST(TerrainPickingRay, PlanetPickJustOutsideTheReferenceSphereLandsOnTheReferenceSphere)
{
    auto heightFn = &ClosedFormHeight;

    float valleyH = 0.0f;
    const Vector3 up = DeepestValleyDirection(valleyH);
    ASSERT_LT(valleyH, -30.0f) << "no valley below the reference sphere to look across";

    constexpr float kAltitudeAboveReference = 0.5f;
    const float camRadius = kTestPlanetRadius + kAltitudeAboveReference;
    ASSERT_GT(camRadius, kTestPlanetRadius) << "this must take the analytic outside branch";
    const Vector3 origin = up * camRadius;

    constexpr float kDepressionRadians = 10.0f * 3.14159265f / 180.0f;
    const Vector3 east = TangentTo(up);
    const Vector3 dir = east * std::cos(kDepressionRadians) - up * std::sin(kDepressionRadians);

    float oracleT = 0.0f;
    ASSERT_TRUE(OracleFirstGroundHit(origin, dir, kTestPlanetRadius, oracleT));

    Ray3D ray;
    ray.origin = origin;
    ray.direction = dir;
    float t = 0.0f;
    Vector3 pos{}, normal{};
    ASSERT_TRUE(SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, heightFn, t, pos, normal));

    EXPECT_NEAR(valleyH, -56.11f, 0.05f);
    EXPECT_NEAR(oracleT, 339.60f, 0.5f);
    EXPECT_NEAR(t, 2.89f, 0.05f);
    EXPECT_NEAR(oracleT - t, 336.71f, 0.5f)
        << "the outside branch answers short of the drawn ground by this much";
    // The reported hit sits on the REFERENCE sphere: RefinePlanetHit's corrected sphere (radius
    // + a negative height) is unreachable, so the seed survives untouched.
    EXPECT_NEAR(pos.Length(), kTestPlanetRadius, 0.5f);
    EXPECT_GT(std::abs(pos.Length() - (kTestPlanetRadius + heightFn(pos.x, pos.y, pos.z))), 50.0f)
        << "a hit that far off the drawn surface is a wrong hit, not a miss";
}

// The same failure swept across the whole visible disc from a 1.5 R orbit: the impact parameter
// runs from the sub-camera point out to the envelope shell at each of 32 azimuths, and every ray
// whose drawn ground the oracle finds is compared with the pick. The worst positional error is
// 175.19 m — nearly twice the +/- 90 m relief envelope — at 95% of the silhouette, and 33 of the
// 3937 drawn rays are not reported at all: they clear the reference sphere, so the analytic
// solve has no root to seed even though the renderer draws ground along them.
TEST(TerrainPickingRay, PlanetPickNearTheLimbLandsShortOfTheDrawnGround)
{
    auto heightFn = &ClosedFormHeight;

    // The whole visible disc from one orbit pose, not one great circle: the limb error is a
    // function of the terrain the ray grazes, so a single azimuth samples one path across the
    // relief and can miss the worst case entirely.
    const Vector3 up(0.0f, 1.0f, 0.0f);
    const Vector3 axisA(1.0f, 0.0f, 0.0f);
    const Vector3 axisB(0.0f, 0.0f, 1.0f);
    const Vector3 origin = up * (kTestPlanetRadius * 1.5f);
    const float shell = kTestPlanetRadius + ReliefEnvelope();
    const float originLength = origin.Length();

    constexpr int kAzimuths = 32;
    constexpr int kImpactSteps = 128;
    int   drawnRays = 0;
    int   unreportedRays = 0;
    int   worstAzimuth = -1;
    int   worstImpact = -1;
    float worstError = 0.0f;
    for (int a = 0; a < kAzimuths; ++a)
    {
        const float phi =
            6.2831853f * (static_cast<float>(a) + 0.5f) / static_cast<float>(kAzimuths);
        const Vector3 east = axisA * std::cos(phi) + axisB * std::sin(phi);
        for (int i = 0; i < kImpactSteps; ++i)
        {
            // Impact parameter as a fraction of the silhouette: 0 straight down at the
            // sub-camera point, 1 grazing the outermost ground the renderer can draw.
            const float fraction =
                (static_cast<float>(i) + 0.5f) / static_cast<float>(kImpactSteps);
            const float alpha = std::asin(fraction * shell / originLength);
            const Vector3 dir = east * std::sin(alpha) - up * std::cos(alpha);

            float oracleT = 0.0f;
            if (!OracleFirstGroundHit(origin, dir, kTestPlanetRadius, oracleT))
                continue; // the renderer draws no ground along this ray
            ++drawnRays;

            Ray3D ray;
            ray.origin = origin;
            ray.direction = dir;
            float t = 0.0f;
            Vector3 pos{}, normal{};
            if (!SolveFromCenter(ray, kTestPlanetRadius, 100000.0f, heightFn, t, pos,
                                 normal))
            {
                ++unreportedRays;
                continue;
            }

            const float error = (origin + dir * oracleT - pos).Length();
            if (error > worstError)
            {
                worstError = error;
                worstAzimuth = a;
                worstImpact = i;
            }
        }
    }

    const float worstFraction =
        (static_cast<float>(worstImpact) + 0.5f) / static_cast<float>(kImpactSteps);

    EXPECT_EQ(drawnRays, 3937);
    EXPECT_EQ(unreportedRays, 33)
        << "a ray that clears the reference sphere but grazes a relief peak has no analytic seed";
    // The worst ray oscillates through all six refinement steps, and one step has a discriminant
    // near zero. Thus the last bit of Vector3::Dot or of std::sin in the relief moves this error.
    EXPECT_NEAR(worstError, 175.19f, 0.5f) << "worst at azimuth index " << worstAzimuth;
    EXPECT_NEAR(worstFraction, 0.949f, 0.01f);
    EXPECT_GT(worstError, ReliefEnvelope())
        << "the error is not bounded by the relief envelope";
}
