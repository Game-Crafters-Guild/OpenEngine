#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <random>
#include <thread>
#include <vector>

#include "DeathTestChild.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "Core/Engine.h"  // EngineCore::IsInitialized — the never-touches-EngineCore lock only
#include "ECS/ECSTemplates.h"  // World::AddComponent<T> bodies for real-entity tests
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"
#include "Scene/SceneTlas.h"

namespace
{

using namespace GameEngine;
using namespace GameEngine::Scene;

using GameEngine::Engine::Renderer::RenderExtractionSystem;

// Build a synthetic WorldRenderableRecord for an entity with axis-aligned
// bounds at the given world position. Identity rotation, unit scale.
RenderExtractionSystem::WorldRenderableRecord MakeRecordAt(
    ECS::EntityHandle entity,
    const Mathematics::WorldPosition& worldPos,
    const Mathematics::Vector3& halfExtents = {0.5f, 0.5f, 0.5f},
    uint32 layerMask = 0xFFFFFFFFu,
    uint32 version = 1u)
{
    RenderExtractionSystem::WorldRenderableRecord rec{};
    rec.entity = entity;
    // Identity rotation + unit scale; translate to worldPos.
    rec.worldTransform.Position = worldPos;
    rec.worldTransform.Version = version;

    rec.meshRenderer.RenderLayers = GameEngine::Rendering::RenderLayerMask{layerMask};

    rec.hasBounds = true;
    rec.bounds.Box.center      = {0.0f, 0.0f, 0.0f};
    rec.bounds.Box.halfExtents = halfExtents;
    return rec;
}

RenderExtractionSystem::WorldRenderableRecord MakeRecord(
    ECS::EntityHandle entity,
    const Mathematics::Vector3& worldPos,
    const Mathematics::Vector3& halfExtents = {0.5f, 0.5f, 0.5f},
    uint32 layerMask = 0xFFFFFFFFu,
    uint32 version = 1u)
{
    return MakeRecordAt(entity, Mathematics::WorldPosition::FromVector3(worldPos), halfExtents, layerMask, version);
}

ECS::EntityHandle MakeHandle(uint32 bits)
{
    return ECS::EntityHandle::FromBits(bits);
}

// Brute-force "did this AABB get hit by the ray under MaxDistance?" — used
// as the parity reference for TraverseRay correctness.
bool BruteForceRayHits(const Mathematics::Ray3D& ray,
                       const Mathematics::AABB& worldBox,
                       float32 maxDistance)
{
    float32 te = 0.0f, tx = 0.0f;
    if (!Mathematics::IntersectRayAABB(ray, worldBox, te, tx))
        return false;
    return te < maxDistance;
}

// The ray with its 32-bit origin widened, exactly, to a world position.
Mathematics::WorldRay ToWorldRay(const Mathematics::Ray3D& ray)
{
    return Mathematics::WorldRay{Mathematics::WorldPosition::FromVector3(ray.origin), ray.direction};
}

// The six inward planes of the axis-aligned cube with half size `halfSize` around `center`, relative
// to the world origin.
std::array<Mathematics::Plane, 6> CubePlanes(const Mathematics::Vector3& center, float32 halfSize)
{
    return {{
        {{ 1.0f, 0.0f, 0.0f}, halfSize - center.x}, {{-1.0f, 0.0f, 0.0f}, halfSize + center.x},
        {{ 0.0f, 1.0f, 0.0f}, halfSize - center.y}, {{ 0.0f,-1.0f, 0.0f}, halfSize + center.y},
        {{ 0.0f, 0.0f, 1.0f}, halfSize - center.z}, {{ 0.0f, 0.0f,-1.0f}, halfSize + center.z},
    }};
}

// Test fixture: clears the per-World TLAS registry between tests so state
// doesn't bleed across cases.
class SceneTlasFixture : public ::testing::Test
{
protected:
    void TearDown() override
    {
        ClearAllSceneTlasForTesting();
    }
};

}  // anon

// ---- Existing minimal smoke tests --------------------------------------

TEST_F(SceneTlasFixture, EmptyTlasReturnsZero)
{
    SceneTlas tlas;
    EXPECT_TRUE(tlas.IsEmpty());
    EXPECT_EQ(tlas.InstanceCount(), 0u);
    EXPECT_EQ(tlas.NodeCount(), 0u);

    Mathematics::Ray3D ray{};
    ray.origin    = {0.0f, 0.0f, 0.0f};
    ray.direction = {0.0f, 0.0f, 1.0f};

    int hits = 0;
    auto cb = [&](const TlasInstance&, float32, float32) { ++hits; return true; };
    tlas.TraverseRay(ToWorldRay(ray), {}, cb);
    EXPECT_EQ(hits, 0);
}

// ---- SyncFromRecords structural correctness ----------------------------

TEST_F(SceneTlasFixture, SyncFromRecordsInsertsEntity)
{
    ECS::World world;
    SceneTlas tlas;

    auto eh = MakeHandle(1);
    std::vector recs{ MakeRecord(eh, {5.0f, 0.0f, 0.0f}) };

    tlas.SyncFromRecords(recs);
    EXPECT_TRUE(tlas.Contains(eh));
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_FALSE(tlas.IsEmpty());
}

TEST_F(SceneTlasFixture, SyncFromRecordsDespawnsRemovedEntity)
{
    ECS::World world;
    SceneTlas tlas;

    auto e1 = MakeHandle(1);
    auto e2 = MakeHandle(2);
    std::vector first{ MakeRecord(e1, {0,0,0}), MakeRecord(e2, {10,0,0}) };
    tlas.SyncFromRecords(first);
    EXPECT_EQ(tlas.InstanceCount(), 2u);

    // Drop e2 from the records — TLAS should despawn it.
    std::vector second{ MakeRecord(e1, {0,0,0}) };
    tlas.SyncFromRecords(second);
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_TRUE(tlas.Contains(e1));
    EXPECT_FALSE(tlas.Contains(e2));
}

TEST_F(SceneTlasFixture, SyncFromRecordsBoundslessGetsDefaultUnitBounds)
{
    // Boundsless entities (no LocalBounds component) — typical of primitives
    // like Sphere/Plane that PrimitiveGenerator doesn't populate — must
    // remain pickable. The TLAS synthesizes a default unit-cube AABB
    // around the entity's world position, matching the legacy
    // RaycastScene fallback before Phase E.
    ECS::World world;
    SceneTlas tlas;

    auto eh = MakeHandle(1);
    auto rec = MakeRecord(eh, {0,0,0});
    rec.hasBounds = false;

    tlas.SyncFromRecords(std::vector{rec});
    EXPECT_TRUE(tlas.Contains(eh));
    EXPECT_EQ(tlas.InstanceCount(), 1u);

    // Ray straight through origin should hit the default unit-cube leaf.
    Mathematics::Ray3D ray;
    ray.origin    = {0,0,-10};
    ray.direction = {0,0,1};

    int hits = 0;
    auto cb = [&](const TlasInstance&, float32, float32) { ++hits; return true; };
    tlas.TraverseRay(ToWorldRay(ray), {}, cb);
    EXPECT_EQ(hits, 1);
}

TEST_F(SceneTlasFixture, SyncFromRecordsRefitsOnVersionChange)
{
    ECS::World world;
    SceneTlas tlas;

    auto eh = MakeHandle(1);
    // First sync at origin with version=1.
    tlas.SyncFromRecords(std::vector{MakeRecord(eh, {0,0,0}, {0.5f, 0.5f, 0.5f}, 0xFFFFFFFFu, 1u)});

    // Ray straight at (0, 0, -10) along +Z hits the unit cube at origin.
    Mathematics::Ray3D ray;
    ray.origin    = {0.0f, 0.0f, -10.0f};
    ray.direction = {0.0f, 0.0f,   1.0f};

    int hits = 0;
    auto cb = [&](const TlasInstance&, float32, float32) { ++hits; return true; };
    tlas.TraverseRay(ToWorldRay(ray), {}, cb);
    EXPECT_EQ(hits, 1);

    // Re-sync at (100, 0, 0) with bumped version. Same ray should now miss.
    tlas.SyncFromRecords(std::vector{MakeRecord(eh, {100,0,0}, {0.5f, 0.5f, 0.5f}, 0xFFFFFFFFu, 2u)});
    hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, cb);
    EXPECT_EQ(hits, 0);
}

// ---- TraverseRay correctness -------------------------------------------

TEST_F(SceneTlasFixture, TraverseRayHitsBoxOnAxis)
{
    ECS::World world;
    SceneTlas tlas;
    auto eh = MakeHandle(1);
    tlas.SyncFromRecords(std::vector{MakeRecord(eh, {0,0,5})});

    Mathematics::Ray3D ray;
    ray.origin    = {0,0,0};
    ray.direction = {0,0,1};

    int hits = 0;
    float32 capturedTEnter = -1.0f;
    auto cb = [&](const TlasInstance& inst, float32 tEnter, float32) {
        ++hits;
        capturedTEnter = tEnter;
        EXPECT_EQ(inst.Entity, eh);
        return true;
    };
    tlas.TraverseRay(ToWorldRay(ray), {}, cb);
    EXPECT_EQ(hits, 1);
    // Box at z=5 with halfExtents 0.5 → entry at z=4.5.
    EXPECT_NEAR(capturedTEnter, 4.5f, 1e-4f);
}

TEST_F(SceneTlasFixture, TraverseRayMissesOffAxis)
{
    ECS::World world;
    SceneTlas tlas;
    tlas.SyncFromRecords(std::vector{MakeRecord(MakeHandle(1), {0,0,5})});

    Mathematics::Ray3D ray;
    ray.origin    = {100, 100, 0};
    ray.direction = {0,   0,   1};

    int hits = 0;
    auto cb = [&](const TlasInstance&, float32, float32) { ++hits; return true; };
    tlas.TraverseRay(ToWorldRay(ray), {}, cb);
    EXPECT_EQ(hits, 0);
}

TEST_F(SceneTlasFixture, TraverseRayDispatchesInTEnterOrder)
{
    ECS::World world;
    SceneTlas tlas;
    auto e1 = MakeHandle(1);
    auto e2 = MakeHandle(2);
    auto e3 = MakeHandle(3);
    // 3 boxes along +Z at z=10, 5, 15.
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e1, {0,0,10}),
        MakeRecord(e2, {0,0, 5}),
        MakeRecord(e3, {0,0,15}),
    });

    Mathematics::Ray3D ray;
    ray.origin    = {0,0,0};
    ray.direction = {0,0,1};

    std::vector<ECS::EntityHandle> visitOrder;
    auto cb = [&](const TlasInstance& inst, float32, float32) {
        visitOrder.push_back(inst.Entity);
        return true;
    };
    tlas.TraverseRay(ToWorldRay(ray), {}, cb);
    ASSERT_EQ(visitOrder.size(), 3u);
    // e2 (z=5) first, then e1 (z=10), then e3 (z=15).
    EXPECT_EQ(visitOrder[0], e2);
    EXPECT_EQ(visitOrder[1], e1);
    EXPECT_EQ(visitOrder[2], e3);
}

TEST_F(SceneTlasFixture, TraverseRayLayerMaskFilters)
{
    ECS::World world;
    SceneTlas tlas;
    auto e1 = MakeHandle(1);  // layer bit 0
    auto e2 = MakeHandle(2);  // layer bit 1
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e1, {0,0,5}, {0.5f,0.5f,0.5f}, 0x1u),
        MakeRecord(e2, {0,0,5}, {0.5f,0.5f,0.5f}, 0x2u),
    });

    Mathematics::Ray3D ray;
    ray.origin    = {0,0,0};
    ray.direction = {0,0,1};

    // Only bit 1 — e2 only.
    TraverseRayOptions opts;
    opts.LayerMask = GameEngine::Rendering::RenderLayerMask::FromLayer(1);

    std::vector<ECS::EntityHandle> hits;
    auto cb = [&](const TlasInstance& inst, float32, float32) {
        hits.push_back(inst.Entity);
        return true;
    };
    tlas.TraverseRay(ToWorldRay(ray), opts, cb);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0], e2);
}

TEST_F(SceneTlasFixture, TraverseRayIgnoreEntitiesFilters)
{
    ECS::World world;
    SceneTlas tlas;
    auto e1 = MakeHandle(1);
    auto e2 = MakeHandle(2);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e1, {0,0,5}),
        MakeRecord(e2, {0,0,10}),
    });

    Mathematics::Ray3D ray;
    ray.origin    = {0,0,0};
    ray.direction = {0,0,1};

    ECS::EntityHandle ignore[] = {e1};
    TraverseRayOptions opts;
    opts.IgnoreEntities = ignore;

    std::vector<ECS::EntityHandle> hits;
    auto cb = [&](const TlasInstance& inst, float32, float32) {
        hits.push_back(inst.Entity);
        return true;
    };
    tlas.TraverseRay(ToWorldRay(ray), opts, cb);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0], e2);
}

TEST_F(SceneTlasFixture, TraverseRayMaxDistanceClipsFar)
{
    ECS::World world;
    SceneTlas tlas;
    auto e1 = MakeHandle(1);
    auto e2 = MakeHandle(2);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e1, {0,0,5}),
        MakeRecord(e2, {0,0,50}),
    });

    Mathematics::Ray3D ray;
    ray.origin    = {0,0,0};
    ray.direction = {0,0,1};

    TraverseRayOptions opts;
    opts.MaxDistance = 10.0f;

    std::vector<ECS::EntityHandle> hits;
    auto cb = [&](const TlasInstance& inst, float32, float32) {
        hits.push_back(inst.Entity);
        return true;
    };
    tlas.TraverseRay(ToWorldRay(ray), opts, cb);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0], e1);
}

// ---- TraverseRay parity vs brute force ---------------------------------

TEST_F(SceneTlasFixture, TraverseRayParityVsBruteForce)
{
    ECS::World world;
    SceneTlas tlas;

    constexpr int kEntityCount = 100;
    constexpr int kRayCount    = 50;
    std::mt19937 rng(0xC0FFEE);
    // Dense cluster so random rays through it have a meaningful hit rate.
    std::uniform_real_distribution<float32> coord(-10.0f, 10.0f);
    std::uniform_real_distribution<float32> halfDist(0.5f, 2.0f);

    // Build records + remember each entity's world AABB for brute-force.
    std::vector<RenderExtractionSystem::WorldRenderableRecord> recs;
    std::vector<Mathematics::AABB> worldBoxes;
    for (int i = 0; i < kEntityCount; ++i)
    {
        Mathematics::Vector3 pos{coord(rng), coord(rng), coord(rng)};
        Mathematics::Vector3 he{halfDist(rng), halfDist(rng), halfDist(rng)};
        recs.push_back(MakeRecord(MakeHandle(static_cast<uint32>(i + 1)), pos, he));

        // Mirror the AABB the TLAS will compute internally (identity matrix
        // means world AABB = local box translated by pos).
        Mathematics::AABB box;
        box.min = {pos.x - he.x, pos.y - he.y, pos.z - he.z};
        box.max = {pos.x + he.x, pos.y + he.y, pos.z + he.z};
        worldBoxes.push_back(box);
    }
    tlas.SyncFromRecords(recs);

    // Aim rays AT the entity cluster from outside it — guarantees a
    // meaningful hit rate. Origins on sphere of radius 30, targets
    // anywhere inside the [-10, 10]³ cluster.
    std::uniform_real_distribution<float32> originSign(-1.0f, 1.0f);
    std::uniform_real_distribution<float32> targetCoord(-10.0f, 10.0f);

    int totalCompared = 0;
    for (int r = 0; r < kRayCount; ++r)
    {
        Mathematics::Vector3 originDir{originSign(rng), originSign(rng), originSign(rng)};
        if (originDir.Length() < 1e-3f) originDir = {1, 0, 0};
        originDir = originDir.Normalize();
        Mathematics::Vector3 origin{originDir.x * 30.0f, originDir.y * 30.0f, originDir.z * 30.0f};
        Mathematics::Vector3 target{targetCoord(rng), targetCoord(rng), targetCoord(rng)};

        Mathematics::Ray3D ray;
        ray.origin = origin;
        Mathematics::Vector3 dir{target.x - origin.x, target.y - origin.y, target.z - origin.z};
        if (dir.Length() < 1e-3f) dir = {0, 0, 1};
        ray.direction = dir.Normalize();

        // Collect TLAS hits.
        std::vector<ECS::EntityHandle> tlasHits;
        auto cb = [&](const TlasInstance& inst, float32, float32) {
            tlasHits.push_back(inst.Entity);
            return true;
        };
        tlas.TraverseRay(ToWorldRay(ray), {}, cb);

        // Collect brute-force hits.
        std::vector<ECS::EntityHandle> bruteHits;
        for (int i = 0; i < kEntityCount; ++i)
        {
            if (BruteForceRayHits(ray, worldBoxes[i], std::numeric_limits<float32>::infinity()))
                bruteHits.push_back(MakeHandle(static_cast<uint32>(i + 1)));
        }

        // Compare as sets (ordering differs between the two — brute-force
        // is index order, TLAS is tEnter order).
        std::sort(tlasHits.begin(), tlasHits.end());
        std::sort(bruteHits.begin(), bruteHits.end());
        ASSERT_EQ(tlasHits, bruteHits) << "ray " << r;
        totalCompared += static_cast<int>(tlasHits.size());
    }
    // Sanity: at least some rays should have hit.
    EXPECT_GT(totalCompared, 0);
}

// ---- TraverseFrustum correctness ---------------------------------------

TEST_F(SceneTlasFixture, TraverseFrustumSelectsInside)
{
    ECS::World world;
    SceneTlas tlas;
    auto eIn   = MakeHandle(1);
    auto eOut  = MakeHandle(2);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(eIn,  {0,0,0}),
        MakeRecord(eOut, {100,0,0}),
    });

    // 6-plane unit cube around origin. Each plane has normal pointing
    // INWARD; halfspace formula is (n·p + d) ≥ 0 inside.
    // Plane: x ≥ -10  →  normal=(+1,0,0), d=10
    // Plane: x ≤  10  →  normal=(-1,0,0), d=10
    Mathematics::Plane planes[6] = {
        {{ 1, 0, 0}, 10.0f},
        {{-1, 0, 0}, 10.0f},
        {{ 0, 1, 0}, 10.0f},
        {{ 0,-1, 0}, 10.0f},
        {{ 0, 0, 1}, 10.0f},
        {{ 0, 0,-1}, 10.0f},
    };

    std::vector<ECS::EntityHandle> hits;
    auto cb = [&](const TlasInstance& inst) { hits.push_back(inst.Entity); };
    tlas.TraverseFrustum(Mathematics::WorldPosition{}, planes, {}, cb);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0], eIn);
}

// ---- Concurrent traversal smoke ----------------------------------------

TEST_F(SceneTlasFixture, ConcurrentTraverseIsSafe)
{
    ECS::World world;
    SceneTlas tlas;
    std::vector<RenderExtractionSystem::WorldRenderableRecord> recs;
    std::mt19937 rng(0xCAFEBABE);
    std::uniform_real_distribution<float32> coord(-20.0f, 20.0f);
    for (uint32 i = 0; i < 50u; ++i)
        recs.push_back(MakeRecord(MakeHandle(i + 1), {coord(rng), coord(rng), coord(rng)}));
    tlas.SyncFromRecords(recs);

    constexpr int kThreads = 8;
    constexpr int kRaysPerThread = 200;
    std::atomic<int> totalHits{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&, seed = static_cast<uint32>(t * 31 + 1)]() {
            std::mt19937 trng(seed);
            std::uniform_real_distribution<float32> oc(-30.0f, 30.0f);
            std::uniform_real_distribution<float32> dc(-1.0f, 1.0f);
            int localHits = 0;
            auto cb = [&](const TlasInstance&, float32, float32) {
                ++localHits;
                return true;
            };
            for (int r = 0; r < kRaysPerThread; ++r)
            {
                Mathematics::Ray3D ray;
                ray.origin = {oc(trng), oc(trng), oc(trng)};
                Mathematics::Vector3 dir{dc(trng), dc(trng), dc(trng)};
                if (dir.Length() < 1e-3f) dir = {0,0,1};
                ray.direction = dir.Normalize();
                tlas.TraverseRay(ToWorldRay(ray), {}, cb);
            }
            totalHits.fetch_add(localHits, std::memory_order_relaxed);
        });
    }
    for (auto& th : threads) th.join();
    // Sanity: some rays should have hit. The exact count varies with RNG;
    // the real assertion is "no crash, no torn read" which is implicit in
    // the join completing without hangs or ASAN errors.
    EXPECT_GT(totalHits.load(), 0);
}

// ---- Multi-sector replication and traversal ---------------------------------
//
// Sectors are the engine's: 1,024 m cells with planes at (k + 0.5) x 1,024 m, so
// sector (0,0,0) is [-512, 512)^3 and the tests above sit inside it. The cases
// below place entities across those planes to exercise sector routing,
// replication, and cross-sector traversal with per-query entity dedup.

TEST_F(SceneTlasFixture, BoundarySpanningEntityReplicatesIntoOverlappingSectors)
{
    ECS::World world;
    SceneTlas tlas;

    // Bridge across the plane x = 512 between sectors (0,0,0) and (1,0,0):
    // it stretches from x = -88 to x = 1112.
    auto bridge = MakeHandle(42);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(bridge, {512.0f, 0.0f, 0.0f}, {600.0f, 0.5f, 0.5f}),
    });

    // Single entity, two leaves (one per sector).
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 2u);

    // A ray on each side of the plane finds the bridge once.
    for (const float32 x : {100.0f, 900.0f})
    {
        Mathematics::Ray3D ray;
        ray.origin    = {x,    -10.0f, 0.0f};
        ray.direction = {0.0f,   1.0f, 0.0f};
        int hits = 0;
        ECS::EntityHandle hitEntity;
        tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
            ++hits;
            hitEntity = inst.Entity;
            return true;
        });
        EXPECT_EQ(hits, 1) << "x=" << x;
        EXPECT_EQ(hitEntity, bridge) << "x=" << x;
    }
}

TEST_F(SceneTlasFixture, RayDedupReportsReplicatedEntityOnce)
{
    // A ray that crosses BOTH sectors must still report the replicated
    // entity exactly once per query (per-query entity dedup).
    ECS::World world;
    SceneTlas tlas;

    auto bridge = MakeHandle(7);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(bridge, {512.0f, 0.0f, 0.0f}, {600.0f, 0.5f, 0.5f}),
    });

    // Ray sweeps from negative X through both sectors.
    Mathematics::Ray3D ray;
    ray.origin    = {-200.0f, 0.0f, 0.0f};
    ray.direction = { 1.0f,  0.0f, 0.0f};
    int hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
        EXPECT_EQ(inst.Entity, bridge);
        ++hits;
        return true;
    });
    EXPECT_EQ(hits, 1);  // not 2
}

TEST_F(SceneTlasFixture, RayDedupReplicatesAcross8SectorsReportsOnce)
{
    // Plan-required "must pass" critical case: an entity replicated into
    // 8 sectors (2x2x2) reports exactly once when a ray clips all of them.
    // Bridge-like AABB centered at the corner of 8 sectors, (512, 512, 512).
    ECS::World world;
    SceneTlas tlas;

    // Bounds straddle sector indices {0,1} on every axis: (0..1024)
    // intersects sector(0,...) and sector(1,...) in each axis.
    auto cube = MakeHandle(101);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(cube, {512.0f, 512.0f, 512.0f}, {512.0f, 512.0f, 512.0f}),
    });
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 8u);

    // Ray crossing all 8 sectors diagonally — must report cube once.
    Mathematics::Ray3D ray;
    ray.origin    = {-2000.0f, -2000.0f, -2000.0f};
    ray.direction = {   1.0f,    1.0f,    1.0f};
    Mathematics::Vector3 d = ray.direction;
    const float32 len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    ray.direction = {d.x / len, d.y / len, d.z / len};
    int hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
        EXPECT_EQ(inst.Entity, cube);
        ++hits;
        return true;
    });
    EXPECT_EQ(hits, 1);  // not 8
}

TEST_F(SceneTlasFixture, FrustumDedupReportsReplicatedEntityOnce)
{
    ECS::World world;
    SceneTlas tlas;

    auto bridge = MakeHandle(7);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(bridge, {512.0f, 0.0f, 0.0f}, {600.0f, 0.5f, 0.5f}),
    });
    ASSERT_EQ(tlas.GetLeafCountForTesting(), 2u);

    int hits = 0;
    tlas.TraverseFrustum(Mathematics::WorldPosition{}, CubePlanes({512.0f, 0.0f, 0.0f}, 2000.0f), {},
        [&](const TlasInstance& inst) {
            EXPECT_EQ(inst.Entity, bridge);
            ++hits;
        });
    EXPECT_EQ(hits, 1);
}

TEST_F(SceneTlasFixture, MultipleEntitiesAcrossSectorsAllSelectableByRay)
{
    // Three small entities in three different sectors. A long ray sweeping
    // through all three should pick up each, in front-to-back order.
    ECS::World world;
    SceneTlas tlas;

    auto a = MakeHandle(1);  // sector (0,0,0) at x=-300
    auto b = MakeHandle(2);  // sector (2,0,0) at x=1740
    auto c = MakeHandle(3);  // sector (4,0,0) at x=3790
    tlas.SyncFromRecords(std::vector{
        MakeRecord(a, {-300.0f, 0.0f, 0.0f}),
        MakeRecord(b, {1740.0f, 0.0f, 0.0f}),
        MakeRecord(c, {3790.0f, 0.0f, 0.0f}),
    });

    EXPECT_EQ(tlas.InstanceCount(), 3u);

    Mathematics::Ray3D ray;
    ray.origin    = {-500.0f, 0.0f, 0.0f};
    ray.direction = {1.0f, 0.0f, 0.0f};
    std::vector<ECS::EntityHandle> hits;
    std::vector<float32> tEntries;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32 te, float32) {
        hits.push_back(inst.Entity);
        tEntries.push_back(te);
        return true;
    });
    ASSERT_EQ(hits.size(), 3u);
    EXPECT_EQ(hits[0], a);
    EXPECT_EQ(hits[1], b);
    EXPECT_EQ(hits[2], c);
    EXPECT_LT(tEntries[0], tEntries[1]);
    EXPECT_LT(tEntries[1], tEntries[2]);
}

TEST_F(SceneTlasFixture, MigrationAcrossBoundaryUpdatesReplicaSet)
{
    // Entity slides across a sector boundary; replica set should track
    // the new overlap on each Sync.
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(11);

    // Frame 1: entity entirely in sector (0,0,0).
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {-300.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0xFFFFFFFFu, 1u),
    });
    EXPECT_EQ(tlas.InstanceCount(), 1u);

    // A ray in sector (1,0,0) — entity NOT replicated there yet — should miss.
    Mathematics::Ray3D ray;
    ray.origin    = {920.0f, -10.0f, 0.0f};
    ray.direction = {0.0f,   1.0f,  0.0f};
    int hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 0);

    // Frame 2: entity moves to x=920, in sector (1,0,0) only.
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {920.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0xFFFFFFFFu, 2u),
    });
    EXPECT_EQ(tlas.InstanceCount(), 1u);

    hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 1);  // now visible

    // Old sector (0,0,0): a ray there should miss after migration.
    Mathematics::Ray3D oldRay;
    oldRay.origin    = {-300.0f, -10.0f, 0.0f};
    oldRay.direction = { 0.0f,  1.0f, 0.0f};
    hits = 0;
    tlas.TraverseRay(ToWorldRay(oldRay), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 0);
}

TEST_F(SceneTlasFixture, DespawnRemovesEntityFromAllReplicaSectors)
{
    ECS::World world;
    SceneTlas tlas;

    auto bridge = MakeHandle(99);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(bridge, {512.0f, 0.0f, 0.0f}, {600.0f, 0.5f, 0.5f}),
    });
    EXPECT_TRUE(tlas.Contains(bridge));

    // Despawn: empty record set.
    tlas.SyncFromRecords(std::vector<RenderExtractionSystem::WorldRenderableRecord>{});
    EXPECT_FALSE(tlas.Contains(bridge));
    EXPECT_EQ(tlas.InstanceCount(), 0u);

    // Both replica sectors should be cleared. A ray hitting either misses.
    Mathematics::Ray3D ray;
    ray.origin    = {100.0f, -10.0f, 0.0f};
    ray.direction = { 0.0f,  1.0f, 0.0f};
    int hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 0);

    ray.origin = {900.0f, -10.0f, 0.0f};
    hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 0);
}

// ---- Hysteresis on replica-set migration ------------------------------------

TEST_F(SceneTlasFixture, HysteresisHoldsReplicaSetUntilThresholdCrossed)
{
    // A small entity at x = 490 m (sector 0) moves past the sector boundary at x = 512 m: its replica
    // set keeps sector 0 while it moved less than 102.4 m (10% of a sector) and drops it after.
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(101);

    // Frame 1: position x=490, fully in sector (0,0,0).
    auto rec = MakeRecord(e, {490.0f, 0.0f, 0.0f}, {0.1f, 0.1f, 0.1f}, 0xFFFFFFFFu, 1u);
    tlas.SyncFromRecords(std::vector{rec});
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    const uint64 leavesPerSectorAlongX = tlas.GetLeafCountForTesting();

    // A ray inside sector (0,0,0) should hit (entity is there).
    Mathematics::Ray3D rayPrev;
    rayPrev.origin    = {490.0f, -10.0f, 0.0f};
    rayPrev.direction = { 0.0f,  1.0f,  0.0f};
    int hits = 0;
    tlas.TraverseRay(ToWorldRay(rayPrev), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 1);

    // Frame 2: x=530, past the boundary by 18 m with a drift of 40 m. Sector (1,0,0) gets a leaf and
    // sector (0,0,0) keeps its leaf, so a ray at x=530 visits the entity once.
    rec = MakeRecord(e, {530.0f, 0.0f, 0.0f}, {0.1f, 0.1f, 0.1f}, 0xFFFFFFFFu, 2u);
    tlas.SyncFromRecords(std::vector{rec});

    Mathematics::Ray3D rayNew;
    rayNew.origin    = {530.0f, -10.0f, 0.0f};
    rayNew.direction = { 0.0f,  1.0f,  0.0f};
    hits = 0;
    tlas.TraverseRay(ToWorldRay(rayNew), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 1);  // refit covered the leaf's new world bounds
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 2u * leavesPerSectorAlongX);

    // Frame 3: cross the threshold. Move entity to x=720 (230 m from the
    // stable x=490, more than 102.4 m). Hysteresis releases; replica set
    // updates to (1,0,0).
    rec = MakeRecord(e, {720.0f, 0.0f, 0.0f}, {0.1f, 0.1f, 0.1f}, 0xFFFFFFFFu, 3u);
    tlas.SyncFromRecords(std::vector{rec});

    Mathematics::Ray3D rayFar;
    rayFar.origin    = {720.0f, -10.0f, 0.0f};
    rayFar.direction = { 0.0f,  1.0f,  0.0f};
    hits = 0;
    tlas.TraverseRay(ToWorldRay(rayFar), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 1);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), leavesPerSectorAlongX);

    // Frame 4: small wiggle within sector (1,0,0) — must NOT fall back
    // to migrating to (0,0,0) again. With the new stable AABB at x=720
    // the drift to x=680 is 40 m, under the threshold.
    rec = MakeRecord(e, {680.0f, 0.0f, 0.0f}, {0.1f, 0.1f, 0.1f}, 0xFFFFFFFFu, 4u);
    tlas.SyncFromRecords(std::vector{rec});
    EXPECT_EQ(tlas.InstanceCount(), 1u);

    // Strong assertion: a ray at the new position hits, and a ray back at
    // the old sector (0,0,0) misses — confirming no replica leaked back.
    Mathematics::Ray3D rayWiggle;
    rayWiggle.origin    = {680.0f, -10.0f, 0.0f};
    rayWiggle.direction = { 0.0f,  1.0f,  0.0f};
    hits = 0;
    tlas.TraverseRay(ToWorldRay(rayWiggle), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 1);

    Mathematics::Ray3D rayBack;
    rayBack.origin    = {490.0f, -10.0f, 0.0f};
    rayBack.direction = { 0.0f,  1.0f,  0.0f};
    hits = 0;
    tlas.TraverseRay(ToWorldRay(rayBack), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 0);
}

// A box across x = 512 m (home sector 0, leaves in sectors 0 and 1) moves 20 m, to home sector 1,
// where the split gives sector 1 alone: the drift counts the sector change, so both leaves stay.
TEST_F(SceneTlasFixture, HysteresisHoldsAReplicaSetWhenTheHomeSectorChanges)
{
    SceneTlas tlas;
    const auto e = MakeHandle(1);
    tlas.SyncFromRecords(std::vector{ MakeRecord(e, {510.0f, 0.0f, 0.0f}, {10.0f, 0.5f, 0.5f}, 0xFFFFFFFFu, 1u) });
    ASSERT_EQ(tlas.GetLeafCountForTesting(), 2u);
    tlas.SyncFromRecords(std::vector{ MakeRecord(e, {530.0f, 0.0f, 0.0f}, {10.0f, 0.5f, 0.5f}, 0xFFFFFFFFu, 2u) });
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 2u);
}

// ---- Rays and frustums across sectors -----------------------------------------

// Two entities with nine empty sectors between them: a ray finds both, in order along the ray.
TEST_F(SceneTlasFixture, ARayFindsEntitiesOnBothSidesOfEmptySectors)
{
    ECS::World world;
    SceneTlas tlas;

    auto a = MakeHandle(1);  // sector (0,0,0)
    auto b = MakeHandle(2);  // sector (10,0,0) — 9 empty sectors in between
    tlas.SyncFromRecords(std::vector{
        MakeRecord(a, {-300.0f,  0.0f, 0.0f}),
        MakeRecord(b, {10000.0f, 0.0f, 0.0f}),
    });

    Mathematics::Ray3D ray;
    ray.origin    = {-500.0f, 0.0f, 0.0f};
    ray.direction = {1.0f, 0.0f, 0.0f};
    std::vector<ECS::EntityHandle> hits;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
        hits.push_back(inst.Entity);
        return true;
    });
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_EQ(hits[0], a);
    EXPECT_EQ(hits[1], b);
}

// A ray with zero y and z direction components finds an entity two sectors along +x.
TEST_F(SceneTlasFixture, ARayAlongOneAxisFindsAnEntityInAnotherSector)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(3);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {1740.0f, 0.0f, 0.0f}),
    });

    Mathematics::Ray3D ray;
    ray.origin    = {0.0f, 0.0f, 0.0f};
    ray.direction = {1.0f, 0.0f, 0.0f};  // dir.y = dir.z = 0
    int hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 1);
}

TEST_F(SceneTlasFixture, ARayStopsAtItsReachBeforeAFarSector)
{
    // Entity at sector (10, 0, 0) — but ray's MaxDistance stops short.
    // Should not be reported.
    ECS::World world;
    SceneTlas tlas;

    auto far = MakeHandle(4);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(far, {10000.0f, 0.0f, 0.0f}),
    });

    Mathematics::Ray3D ray;
    ray.origin    = {0.0f, 0.0f, 0.0f};
    ray.direction = {1.0f, 0.0f, 0.0f};
    TraverseRayOptions opts;
    opts.MaxDistance = 2000.0f;  // far entity is at x=10000
    int hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), opts, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 0);
}

TEST_F(SceneTlasFixture, FrustumPreCullSkipsNonOverlappingSectors)
{
    // A box of half size 600 around (0,0,0) visits the entity of sector (0,0,0) and not the one
    // of sector (10,0,0), centered at x = 10,240 m.
    ECS::World world;
    SceneTlas tlas;

    auto near = MakeHandle(5);
    auto far  = MakeHandle(6);
    tlas.SyncFromRecords(std::vector{
        MakeRecord(near, {10.0f,    0.0f, 0.0f}),
        MakeRecord(far,  {10000.0f, 0.0f, 0.0f}),
    });

    std::vector<ECS::EntityHandle> hits;
    tlas.TraverseFrustum(Mathematics::WorldPosition{}, CubePlanes({0.0f, 0.0f, 0.0f}, 600.0f), {},
        [&](const TlasInstance& inst) { hits.push_back(inst.Entity); });
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0], near);
}

// Rays and box frustums over boxes spread across several sectors visit exactly the boxes they touch,
// as a test of every box finds them.
TEST_F(SceneTlasFixture, QueriesAcrossSeveralSectorsVisitTheBoxesTheyTouch)
{
    ECS::World world;
    SceneTlas tlas;

    constexpr uint32 kSmallCount = 300u;
    constexpr uint32 kLargeCount = 12u;
    std::mt19937 rng(0x5EC7025u);
    std::uniform_real_distribution<float32> horizontal(-3000.0f, 3000.0f);
    std::uniform_real_distribution<float32> vertical(-700.0f, 700.0f);
    std::uniform_real_distribution<float32> smallHalf(1.0f, 40.0f);
    std::uniform_real_distribution<float32> largeHalf(200.0f, 700.0f);

    std::vector<RenderExtractionSystem::WorldRenderableRecord> recs;
    std::vector<Mathematics::AABB> boxes;
    for (uint32 i = 0; i < kSmallCount + kLargeCount; ++i)
    {
        auto& halfDist = i < kSmallCount ? smallHalf : largeHalf;
        const Mathematics::Vector3 pos{horizontal(rng), vertical(rng), horizontal(rng)};
        const Mathematics::Vector3 he{halfDist(rng), halfDist(rng), halfDist(rng)};
        recs.push_back(MakeRecord(MakeHandle(i + 1u), pos, he));
        boxes.push_back({pos - he, pos + he});
    }
    tlas.SyncFromRecords(recs);

    std::uniform_real_distribution<float32> reach(500.0f, 4000.0f);
    std::uniform_real_distribution<float32> regionHalf(100.0f, 1500.0f);
    std::size_t rayHits = 0, frustumHits = 0;

    for (int r = 0; r < 80; ++r)
    {
        Mathematics::Ray3D ray;
        ray.origin = {1.2f * horizontal(rng), 1.5f * vertical(rng), 1.2f * horizontal(rng)};
        const Mathematics::Vector3 target{horizontal(rng), vertical(rng), horizontal(rng)};
        ray.direction = (target - ray.origin).Normalize();
        TraverseRayOptions options;
        if (r % 2 == 1)
            options.MaxDistance = reach(rng);

        std::vector<ECS::EntityHandle> found;
        tlas.TraverseRay(ToWorldRay(ray), options, [&found](const TlasInstance& inst, float32, float32) {
            found.push_back(inst.Entity);
            return true;
        });
        std::vector<ECS::EntityHandle> expected;
        for (uint32 i = 0; i < boxes.size(); ++i)
            if (BruteForceRayHits(ray, boxes[i], options.MaxDistance))
                expected.push_back(MakeHandle(i + 1u));
        std::sort(found.begin(), found.end());
        EXPECT_EQ(found, expected) << "ray " << r;
        rayHits += expected.size();
    }

    for (int f = 0; f < 30; ++f)
    {
        const Mathematics::Vector3 center{horizontal(rng), vertical(rng), horizontal(rng)};
        const Mathematics::Vector3 half{regionHalf(rng), regionHalf(rng), regionHalf(rng)};
        const Mathematics::AABB region{center - half, center + half};
        const Mathematics::Plane planes[6] = {
            {{ 1, 0, 0}, -region.min.x}, {{-1, 0, 0}, region.max.x},
            {{ 0, 1, 0}, -region.min.y}, {{ 0,-1, 0}, region.max.y},
            {{ 0, 0, 1}, -region.min.z}, {{ 0, 0,-1}, region.max.z},
        };
        std::vector<ECS::EntityHandle> found;
        tlas.TraverseFrustum(Mathematics::WorldPosition{}, planes, {},
                             [&found](const TlasInstance& inst) { found.push_back(inst.Entity); });
        std::vector<ECS::EntityHandle> expected;
        for (uint32 i = 0; i < boxes.size(); ++i)
            if (!Mathematics::AABB::Intersection(boxes[i], region).IsEmpty())
                expected.push_back(MakeHandle(i + 1u));
        std::sort(found.begin(), found.end());
        EXPECT_EQ(found, expected) << "frustum " << f;
        frustumHits += expected.size();
    }

    EXPECT_GT(rayHits, 0u);
    EXPECT_GT(frustumHits, 0u);
}

// Sector (0,0,0) is [-512, 512)^3, the engine's split: a box inside it makes one leaf even where it
// crosses x = 0, y = 0 or z = 0, and a scene inside it makes one leaf per entity.
TEST_F(SceneTlasFixture, BoxesInsideTheOriginSectorMakeOneLeafEach)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(1);
    tlas.SyncFromRecords(std::vector{ MakeRecord(e, {100.0f, 0.0f, 0.0f}) });
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 1u);

    Mathematics::Ray3D ray;
    ray.origin    = {100.0f, -10.0f, 0.0f};
    ray.direction = {  0.0f,   1.0f, 0.0f};
    int hits = 0;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        ++hits; return true;
    });
    EXPECT_EQ(hits, 1);

    constexpr uint32 kSceneCount = 200u;
    std::mt19937 rng(0x0A1u);
    std::uniform_real_distribution<float32> coord(-400.0f, 400.0f);
    std::uniform_real_distribution<float32> halfDist(0.5f, 50.0f);
    std::vector<RenderExtractionSystem::WorldRenderableRecord> recs;
    for (uint32 i = 0; i < kSceneCount; ++i)
    {
        const Mathematics::Vector3 pos{coord(rng), coord(rng), coord(rng)};
        const Mathematics::Vector3 he{halfDist(rng), halfDist(rng), halfDist(rng)};
        recs.push_back(MakeRecord(MakeHandle(i + 1u), pos, he));
    }
    tlas.SyncFromRecords(recs);
    EXPECT_EQ(tlas.InstanceCount(), kSceneCount);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), kSceneCount);
}

// ---- Far from the world origin --------------------------------------------
//
// Each far test has the same layout at the origin as its control arm. The far base is far in X and
// Z, as a planar world is; there a 32-bit value has a step of 1/32 m.

namespace
{

constexpr Mathematics::WorldPosition kOriginBase{0.0, 0.0, 0.0};
constexpr Mathematics::WorldPosition kFarBase{300000.0, 0.0, -300000.0};

// A box 10 mm wide.
const Mathematics::Vector3 kHalfCentimeter{0.005f, 0.005f, 0.005f};

// How many times a ray straight up from 10 m below `at` visits `e`.
int VerticalRayHitCount(const SceneTlas& tlas, const Mathematics::WorldPosition& at, ECS::EntityHandle e)
{
    const Mathematics::WorldRay ray{{at.X, at.Y - 10.0, at.Z}, {0.0f, 1.0f, 0.0f}};
    int hits = 0;
    tlas.TraverseRay(ray, {}, [&](const TlasInstance& inst, float32, float32) {
        if (inst.Entity == e) ++hits;
        return true;
    });
    return hits;
}

}  // anon

// A frustum plane in the frame of the base keeps a 10 mm cube that reaches 1 mm past it and drops one
// that stops 5 mm short of it, 300 km out as at the origin. The plane is x >= 0.016 m past the base.
TEST_F(SceneTlasFixture, AFrustumPlaneKeepsAndDropsSmallBoxesAtTheOriginAnd300KilometersOut)
{
    for (const Mathematics::WorldPosition& base : {kOriginBase, kFarBase})
    {
        SceneTlas tlas;
        const auto reaching = MakeHandle(1);
        const auto stopping = MakeHandle(2);
        tlas.SyncFromRecords(std::vector{
            MakeRecordAt(reaching, base + Mathematics::Vector3{0.012f, 0.0f, 0.0f}, kHalfCentimeter),
            MakeRecordAt(stopping, base + Mathematics::Vector3{0.006f, 0.0f, 0.0f}, kHalfCentimeter),
        });
        const Mathematics::Plane plane{{1.0f, 0.0f, 0.0f}, -0.016f};
        std::vector<ECS::EntityHandle> ids;
        tlas.TraverseFrustum(base, std::span(&plane, 1), {},
                             [&ids](const TlasInstance& inst) { ids.push_back(inst.Entity); });
        EXPECT_EQ(ids, std::vector<ECS::EntityHandle>{reaching}) << "base x " << base.X;
    }
}

// A box 20 mm wide across a sector boundary is found once by a ray on each side of the boundary:
// at x = 300,544 m between sectors 293 and 294, and at x = 512 m between sectors 0 and 1.
TEST_F(SceneTlasFixture, ABoxAcrossASectorBoundaryIsFoundOnEachSideAtTheOriginAnd300KilometersOut)
{
    struct Arm { Mathematics::WorldPosition Center; double RayBelowX; double RayAboveX; };
    const Arm arms[] = {
        {{511.996, 0.0, 0.0}, 511.990, 512.004},
        {{300543.996, 0.0, kFarBase.Z}, 300543.990, 300544.004},
    };
    for (const Arm& arm : arms)
    {
        SceneTlas tlas;
        const auto box = MakeHandle(1);
        tlas.SyncFromRecords(std::vector{ MakeRecordAt(box, arm.Center, {0.010f, 0.5f, 0.5f}) });
        EXPECT_EQ(VerticalRayHitCount(tlas, {arm.RayBelowX, 0.0, arm.Center.Z}, box), 1) << "x " << arm.RayBelowX;
        EXPECT_EQ(VerticalRayHitCount(tlas, {arm.RayAboveX, 0.0, arm.Center.Z}, box), 1) << "x " << arm.RayAboveX;
    }
}

// A box wholly in one sector, 2 mm short of the boundary, is found by a ray 3 mm short of the
// boundary: [300,543.980, 300,543.998] m in sector 293, and [511.980, 511.998] m in sector 0.
TEST_F(SceneTlasFixture, ABoxJustShortOfASectorBoundaryIsFoundAtTheOriginAnd300KilometersOut)
{
    struct Arm { Mathematics::WorldPosition Center; double RayX; };
    const Arm arms[] = {
        {{511.989, 0.0, 0.0}, 511.995},
        {{300543.989, 0.0, kFarBase.Z}, 300543.995},
    };
    for (const Arm& arm : arms)
    {
        SceneTlas tlas;
        const auto box = MakeHandle(1);
        tlas.SyncFromRecords(std::vector{ MakeRecordAt(box, arm.Center, {0.009f, 0.5f, 0.5f}) });
        EXPECT_EQ(VerticalRayHitCount(tlas, {arm.RayX, 0.0, arm.Center.Z}, box), 1) << "x " << arm.RayX;
    }
}

// A ray from +X to -X crosses an empty sector gap and hits the entity in the negative-X sector.
TEST_F(SceneTlasFixture, ARayAlongMinusXFindsAnEntityInANegativeSector)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(1);
    // Entity at sector (-3, 0, 0) (world x = -3300 with halfExtent 0.5).
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {-3300.0f, 0.0f, 0.0f}),
    });

    // Ray from +X heading -X, must traverse empty sectors 3 to -2
    // before reaching the entity.
    Mathematics::Ray3D ray;
    ray.origin    = {3500.0f, 0.0f, 0.0f};
    ray.direction = {-1.0f,  0.0f, 0.0f};

    int hits = 0;
    ECS::EntityHandle hitEntity;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
        ++hits;
        hitEntity = inst.Entity;
        return false;
    });
    EXPECT_EQ(hits, 1);
    EXPECT_EQ(hitEntity, e);
}

// A box crosses a sector plane in three stages, one for each branch of the replica-set migration.
TEST_F(SceneTlasFixture, HysteresisXReplicationOnBoundarySpanningEntity)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(77);

    // Stage 1: the box is wholly in sector 0. Stage 2: it reaches into sector 1 with a drift under
    // the hysteresis: sector 1 gets its leaf at once and sector 0 keeps its leaf. Stage 3: the drift
    // passes 102.4 m, so the set becomes the split's set and sector 0 loses its leaf.

    // Stage 1: x=480, halfExtent=20 → AABB (460, 500). Both ends in sector 0.
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {480.0f, 0.0f, 0.0f}, {20.0f, 0.5f, 0.5f}, 0xFFFFFFFFu, 1u),
    });
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 1u);

    // Stage 2: x=500 → AABB (480, 520), the split's set {0, 1}, a drift of 20 m.
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {500.0f, 0.0f, 0.0f}, {20.0f, 0.5f, 0.5f}, 0xFFFFFFFFu, 2u),
    });
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 2u)
        << "sector 1, which the box newly overlaps, gets its leaf under the hysteresis";

    // Stage 3: x=613 → AABB (593, 633), the split's set {1}, a drift of 133 m.
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {613.0f, 0.0f, 0.0f}, {20.0f, 0.5f, 0.5f}, 0xFFFFFFFFu, 3u),
    });
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 1u);

    // Verify the entity is actually pickable in its new sector and not in
    // its old one.
    auto pickAt = [&](float32 x) -> bool {
        Mathematics::Ray3D ray;
        ray.origin    = {x, -10.0f, 0.0f};
        ray.direction = { 0.0f,  1.0f, 0.0f};
        bool hit = false;
        tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
            if (inst.Entity == e) hit = true;
            return false;
        });
        return hit;
    };
    EXPECT_FALSE(pickAt(480.0f));  // old position; entity moved away
    EXPECT_TRUE(pickAt(613.0f));   // new position in sector 1
}

// ---- The tree over the occupied sectors, and the replica rule ----------------

namespace
{

// The ids that `ray` visits, in visit order.
std::vector<ECS::EntityHandle> RayVisits(const SceneTlas& tlas, const Mathematics::WorldRay& ray)
{
    std::vector<ECS::EntityHandle> ids;
    tlas.TraverseRay(ray, {}, [&ids](const TlasInstance& inst, float32, float32) {
        ids.push_back(inst.Entity);
        return true;
    });
    return ids;
}

// The ids that the cube with half size `halfSize` around `center` visits.
std::vector<ECS::EntityHandle> CubeVisits(const SceneTlas& tlas, const Mathematics::WorldPosition& center, float32 halfSize)
{
    std::vector<ECS::EntityHandle> ids;
    tlas.TraverseFrustum(center, CubePlanes({0.0f, 0.0f, 0.0f}, halfSize), {},
                         [&ids](const TlasInstance& inst) { ids.push_back(inst.Entity); });
    return ids;
}

}  // anon

// A box that moved 60 m across a sector edge, under the hysteresis, is found by a ray and a frustum at
// its new place. 300 km out they meet it only in the sector that it newly overlaps.
TEST_F(SceneTlasFixture, ABoxThatMovedAShortWayAcrossASectorEdgeIsFoundAtTheOriginAnd300KilometersOut)
{
    const Mathematics::Vector3 half{0.1f, 0.1f, 0.1f};
    for (const Mathematics::WorldPosition& base : {kOriginBase, kFarBase})
    {
        SceneTlas tlas;
        const auto box = MakeHandle(1);
        tlas.SyncFromRecords(std::vector{
            MakeRecordAt(box, base + Mathematics::Vector3{500.0f, 0.0f, 0.0f}, half, 0xFFFFFFFFu, 1u) });
        const Mathematics::WorldPosition moved = base + Mathematics::Vector3{560.0f, 0.0f, 0.0f};
        tlas.SyncFromRecords(std::vector{ MakeRecordAt(box, moved, half, 0xFFFFFFFFu, 2u) });
        EXPECT_EQ(VerticalRayHitCount(tlas, moved, box), 1) << "ray, base x " << base.X;
        EXPECT_EQ(CubeVisits(tlas, moved, 1.0f), std::vector<ECS::EntityHandle>{box}) << "frustum, base x " << base.X;
    }
}

// A ray with infinite reach finds an entity 1,100 km away, past 1,024 sectors along its path.
TEST_F(SceneTlasFixture, ARayFindsAnEntity1100KilometersAway)
{
    SceneTlas tlas;
    const auto nearBox = MakeHandle(1);
    const auto farBox = MakeHandle(2);
    tlas.SyncFromRecords(std::vector{
        MakeRecordAt(nearBox, {0.0, 0.0, 0.0}),
        MakeRecordAt(farBox, {1100000.0, 0.0, 0.0}),
    });
    EXPECT_EQ(RayVisits(tlas, {{0.0, 0.0, 0.0}, {1.0f, 0.0f, 0.0f}}), (std::vector<ECS::EntityHandle>{nearBox, farBox}));
}

// A ray that stops at a hit in its home sector visits that one sector, while sectors 1,000 km away
// along +z and along the ray are occupied.
TEST_F(SceneTlasFixture, ARayThatStopsAtAHitInItsHomeSectorVisitsOneSector)
{
    SceneTlas tlas;
    const auto nearBox = MakeHandle(1);
    tlas.SyncFromRecords(std::vector{
        MakeRecordAt(nearBox, {100.0, 0.0, 0.0}),
        MakeRecordAt(MakeHandle(2), {0.0, 0.0, 1000000.0}),
        MakeRecordAt(MakeHandle(3), {1000000.0, 0.0, 0.0}),
    });
    ECS::EntityHandle firstHit;
    tlas.TraverseRay({{0.0, 0.0, 0.0}, {1.0f, 0.0f, 0.0f}}, {},
                     [&firstHit](const TlasInstance& inst, float32, float32) {
                         firstHit = inst.Entity;
                         return false;
                     });
    EXPECT_EQ(firstHit, nearBox);
    EXPECT_EQ(tlas.GetSectorsVisitedByLastRayForTesting(), 1u);
}

// The sector count of the last ray belongs to the calling thread: a ray on another thread that visits
// two sectors leaves this thread's count of one.
TEST_F(SceneTlasFixture, TheSectorCountOfTheLastRayIsTheCallingThreads)
{
    SceneTlas tlas;
    tlas.SyncFromRecords(std::vector{
        MakeRecordAt(MakeHandle(1), {100.0, 0.0, 0.0}),
        MakeRecordAt(MakeHandle(2), {1000000.0, 0.0, 0.0}),
    });
    const Mathematics::WorldRay ray{{0.0, 0.0, 0.0}, {1.0f, 0.0f, 0.0f}};
    tlas.TraverseRay(ray, {}, [](const TlasInstance&, float32, float32) { return false; });
    ASSERT_EQ(tlas.GetSectorsVisitedByLastRayForTesting(), 1u);

    uint32 otherThreadCount = 0u;
    std::thread other([&tlas, &ray, &otherThreadCount] {
        RayVisits(tlas, ray);
        otherThreadCount = tlas.GetSectorsVisitedByLastRayForTesting();
    });
    other.join();
    EXPECT_EQ(otherThreadCount, 2u);
    EXPECT_EQ(tlas.GetSectorsVisitedByLastRayForTesting(), 1u);
}

// A sector's hits wait for the sectors nearer along the ray: a long box that sector 0 also holds,
// entered by the ray in sector 2, comes after a box entered in sector 1.
TEST_F(SceneTlasFixture, ASectorsHitsWaitForTheSectorsNearerAlongTheRay)
{
    SceneTlas tlas;
    const auto longBox = MakeHandle(1);
    const auto nearBox = MakeHandle(2);
    tlas.SyncFromRecords(std::vector{
        MakeRecordAt(longBox, {1000.0, 185.0, 0.0}, {1000.0f, 15.0f, 1.0f}),
        MakeRecordAt(nearBox, {1000.0, 100.0, 0.0}, {1.0f, 1.0f, 1.0f}),
    });
    ASSERT_EQ(tlas.GetLeafCountForTesting(), 4u);
    // The ray rises 0.1 m per meter: it reaches the long box's floor at y = 170 m, x = 1,700 m.
    const Mathematics::Vector3 direction = Mathematics::Vector3{1.0f, 0.1f, 0.0f}.Normalize();
    EXPECT_EQ(RayVisits(tlas, {{0.0, 0.0, 0.0}, direction}), (std::vector<ECS::EntityHandle>{nearBox, longBox}));
}

// A box that moves 1.6 m across a sector edge, under the hysteresis, gets its leaf at once in the
// sector that it newly overlaps, and a ray that crosses it only there finds it.
TEST_F(SceneTlasFixture, ABoxGetsALeafAtOnceInASectorThatItNewlyOverlaps)
{
    SceneTlas tlas;
    const auto box = MakeHandle(1);
    const Mathematics::Vector3 half{1.0f, 0.5f, 0.5f};
    tlas.SyncFromRecords(std::vector{ MakeRecordAt(box, {1534.0, 10.0, 10.0}, half, 0xFFFFFFFFu, 1u) });
    ASSERT_EQ(tlas.GetLeafCountForTesting(), 1u);
    tlas.SyncFromRecords(std::vector{ MakeRecordAt(box, {1535.6, 10.0, 10.0}, half, 0xFFFFFFFFu, 2u) });
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 2u);
    EXPECT_EQ(RayVisits(tlas, {{1536.3, 0.0, 10.0}, {0.0f, 1.0f, 0.0f}}), std::vector<ECS::EntityHandle>{box});
}

// A box of 8 x 1 x 8 sectors that moves 20 m across a sector edge, under the hysteresis, keeps at most
// 64 replicas: it takes the 64 sectors that it overlaps now, and a ray finds it in the new column.
TEST_F(SceneTlasFixture, AShortMoveUnderTheHysteresisKeepsTheReplicaSetWithinSixtyFourSectors)
{
    SceneTlas tlas;
    const auto box = MakeHandle(1);
    const Mathematics::Vector3 half{3585.0f, 0.5f, 3750.0f};
    tlas.SyncFromRecords(std::vector{ MakeRecordAt(box, {-5.0, 0.0, -250.0}, half, 0xFFFFFFFFu, 1u) });
    ASSERT_EQ(tlas.GetLeafCountForTesting(), 64u);
    tlas.SyncFromRecords(std::vector{ MakeRecordAt(box, {15.0, 0.0, -250.0}, half, 0xFFFFFFFFu, 2u) });
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 64u);
    EXPECT_EQ(RayVisits(tlas, {{3595.0, -10.0, 0.0}, {0.0f, 1.0f, 0.0f}}), std::vector<ECS::EntityHandle>{box});
    EXPECT_TRUE(RayVisits(tlas, {{-3580.0, -10.0, 0.0}, {0.0f, 1.0f, 0.0f}}).empty());
}

// A box over 64 sectors (9 x 1 x 9) has no leaf in a sector. Rays and a frustum find it through the
// list of oversize instances; it leaves the list when it shrinks, and the tree when it despawns.
TEST_F(SceneTlasFixture, ABoxOverSixtyFourSectorsIsFoundByRaysAndAFrustum)
{
    SceneTlas tlas;
    const auto big = MakeHandle(1);
    tlas.SyncFromRecords(std::vector{ MakeRecordAt(big, {0.0, 0.0, 0.0}, {4600.0f, 0.5f, 4600.0f}) });
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_TRUE(tlas.Contains(big));
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 0u);
    EXPECT_EQ(RayVisits(tlas, {{100.0, -10.0, 100.0}, {0.0f, 1.0f, 0.0f}}), std::vector<ECS::EntityHandle>{big});
    EXPECT_EQ(RayVisits(tlas, {{3000.0, -10.0, 3000.0}, {0.0f, 1.0f, 0.0f}}), std::vector<ECS::EntityHandle>{big});
    EXPECT_EQ(CubeVisits(tlas, {3000.0, 0.0, 3000.0}, 1.0f), std::vector<ECS::EntityHandle>{big});

    tlas.SyncFromRecords(std::vector{ MakeRecordAt(big, {0.0, 0.0, 0.0}, {1000.0f, 0.5f, 1000.0f}, 0xFFFFFFFFu, 2u) });
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 9u);
    EXPECT_EQ(RayVisits(tlas, {{100.0, -10.0, 100.0}, {0.0f, 1.0f, 0.0f}}), std::vector<ECS::EntityHandle>{big});
    EXPECT_TRUE(RayVisits(tlas, {{3000.0, -10.0, 3000.0}, {0.0f, 1.0f, 0.0f}}).empty());

    tlas.SyncFromRecords(std::vector<RenderExtractionSystem::WorldRenderableRecord>{});
    EXPECT_EQ(tlas.InstanceCount(), 0u);
    EXPECT_TRUE(RayVisits(tlas, {{100.0, -10.0, 100.0}, {0.0f, 1.0f, 0.0f}}).empty());
}

// The index keeps its stated bound far along a ray: 16 km out a ray finds a box that it enters 1 mm
// inside an edge, with an entry distance within 2.5 mm; 300 km out, 16 mm inside and within 6 cm.
TEST_F(SceneTlasFixture, TheIndexKeepsItsStatedBoundFarAlongARay)
{
    struct Arm { double Distance; double Margin; double EntryBound; };
    const Arm arms[] = { {16000.0, 0.001, 0.0025}, {300000.0, 0.016, 0.06} };
    const Mathematics::Vector3 direction = Mathematics::Vector3{1.0f, 0.0f, 1.0f}.Normalize();
    const Mathematics::WorldPosition origin{0.3, 0.0, 0.7};
    for (const Arm& arm : arms)
    {
        // The ray enters through the box's -x face at `Distance` and leaves through its +z face `Margin`
        // farther along z.
        const double faceX = origin.X + static_cast<double>(direction.x) * arm.Distance;
        const double entryZ = origin.Z + static_cast<double>(direction.z) * arm.Distance;
        const Mathematics::WorldPosition center{faceX + 0.5, 0.0, entryZ - 0.5 + 0.5 * arm.Margin};
        const Mathematics::Vector3 half{0.5f, 0.5f, static_cast<float32>(0.5 + 0.5 * arm.Margin)};
        SceneTlas tlas;
        tlas.SyncFromRecords(std::vector{ MakeRecordAt(MakeHandle(1), center, half) });
        float32 entry = -1.0f;
        tlas.TraverseRay({origin, direction}, {}, [&entry](const TlasInstance&, float32 tEnter, float32) {
            entry = tEnter;
            return false;
        });
        ASSERT_GE(entry, 0.0f) << "distance " << arm.Distance;
        EXPECT_NEAR(entry, arm.Distance, arm.EntryBound) << "distance " << arm.Distance;
    }
}

// ConcurrentTraverseIsSafe stays in one sector. This test spreads entities
// over several sectors and exercises the cross-sector code paths (the tree over the sectors,
// the dispatch in order of entry, the dedup) under concurrent rays.
TEST_F(SceneTlasFixture, ConcurrentTraverseAcrossMultiSectorIsSafe)
{
    ECS::World world;
    SceneTlas tlas;

    // 50 large-ish entities scattered across ±2048 m: about 5x5x5 sectors.
    // HalfExtent=80 gives each entity a 160 m AABB so random rays have a
    // meaningful chance of hitting.
    std::vector<RenderExtractionSystem::WorldRenderableRecord> recs;
    std::mt19937 rng(0xFEEDFACE);
    std::uniform_real_distribution<float32> coord(-2048.0f, 2048.0f);
    for (uint32 i = 0; i < 50u; ++i)
        recs.push_back(MakeRecord(MakeHandle(i + 1),
                                  {coord(rng), coord(rng), coord(rng)},
                                  {80.0f, 80.0f, 80.0f}));
    tlas.SyncFromRecords(recs);

    EXPECT_EQ(tlas.InstanceCount(), 50u);

    constexpr int kThreads = 8;
    constexpr int kRaysPerThread = 400;
    std::atomic<int> totalHits{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&, seed = static_cast<uint32>(t * 37 + 7)]() {
            std::mt19937 trng(seed);
            std::uniform_real_distribution<float32> oc(-3072.0f, 3072.0f);
            std::uniform_real_distribution<float32> dc(-1.0f, 1.0f);
            int localHits = 0;
            auto cb = [&](const TlasInstance&, float32, float32) {
                ++localHits;
                return true;
            };
            for (int r = 0; r < kRaysPerThread; ++r)
            {
                Mathematics::Ray3D ray;
                ray.origin = {oc(trng), oc(trng), oc(trng)};
                Mathematics::Vector3 dir{dc(trng), dc(trng), dc(trng)};
                if (dir.Length() < 1e-3f) dir = {0,0,1};
                ray.direction = dir.Normalize();
                tlas.TraverseRay(ToWorldRay(ray), {}, cb);
            }
            totalHits.fetch_add(localHits, std::memory_order_relaxed);
        });
    }
    for (auto& th : threads) th.join();
    // Real test is "no torn read / data race" — join completing without
    // ASAN/TSAN errors. The numerical assertion is a sanity check that
    // the cross-sector path actually produced hits under load.
    EXPECT_GT(totalHits.load(), 0);
}

// ===========================================================================
// MeshPicking integration scenarios
// ===========================================================================
//
// These tests exercise picker-shaped flows across multiple TLAS features
// without launching the editor binary. They mimic the patterns the scene
// raycast (SceneRaycast) runs during click-pick, drop-placement, marquee
// selection, and hot-reload — but limited to the engine-level surface so
// they run in CI on every commit.
//
// What they catch (vs. the unit fixtures above): cross-feature regressions
// where a change to one phase (e.g. sector replication) silently breaks
// another phase's contract (e.g. dispatch order, dedup, hysteresis stability
// under realistic editor traffic).

namespace
{

// "Drop placement"-style ray: from a height down toward the ground plane.
inline Mathematics::Ray3D DropRay(float32 worldX, float32 worldZ, float32 fromHeight = 50.0f)
{
    Mathematics::Ray3D r;
    r.origin    = {worldX, fromHeight, worldZ};
    r.direction = {0.0f, -1.0f, 0.0f};
    return r;
}

}  // anon

class MeshPickingIntegrationFixture : public ::testing::Test
{
protected:
    void TearDown() override
    {
        ClearAllSceneTlasForTesting();
    }
};

// 1. Drop-placement onto a flat ground plane. Mirrors the editor's
//    "drop a mesh" flow: a ray fired straight down from the cursor's
//    world position should hit the ground entity at the expected depth.
TEST_F(MeshPickingIntegrationFixture, DropPlacementHitsFlatGround)
{
    ECS::World world;
    SceneTlas tlas;

    auto ground = MakeHandle(1);
    auto rec = MakeRecord(ground, {0.0f, 0.0f, 0.0f}, {10.0f, 0.05f, 10.0f});
    tlas.SyncFromRecords(std::vector{rec});

    Mathematics::Ray3D ray = DropRay(2.0f, -3.0f, 50.0f);

    bool hit = false;
    float32 hitT = -1.0f;
    ECS::EntityHandle hitEntity;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32 te, float32) {
        hit   = true;
        hitT  = te;
        hitEntity = inst.Entity;
        return false;  // first hit wins for drop placement
    });
    EXPECT_TRUE(hit);
    EXPECT_EQ(hitEntity, ground);
    // Origin y=50, hit at top of slab (y=0.05). Ray dir.y=-1, so tEnter ≈ 49.95.
    EXPECT_NEAR(hitT, 49.95f, 0.01f);
}

// 2. Marquee-style frustum selects the entities inside the rectangle and
//    misses entities outside. Verifies that the cross-sector frustum traversal
//    and its choice of sectors drop no hit.
TEST_F(MeshPickingIntegrationFixture, MarqueeFrustumSelectsExpectedSubset)
{
    ECS::World world;
    SceneTlas tlas;

    // 5 entities along X, in sectors -2 to 2. Frustum will cover x ∈ [-1100, 1100].
    std::vector<RenderExtractionSystem::WorldRenderableRecord> recs;
    for (uint32 i = 0; i < 5u; ++i)
    {
        const float32 x = -2048.0f + 1024.0f * static_cast<float32>(i);  // -2048, -1024, 0, 1024, 2048
        recs.push_back(MakeRecord(MakeHandle(100u + i), {x, 0.0f, 0.0f}));
    }
    tlas.SyncFromRecords(recs);

    // Frustum covering x ∈ [-1100, 1100], y ∈ [-100, 100], z ∈ [-100, 100].
    Mathematics::Plane planes[6] = {
        {{ 1, 0, 0}, 1100.0f},  // x ≥ -1100
        {{-1, 0, 0}, 1100.0f},  // x ≤  1100
        {{ 0, 1, 0}, 100.0f},
        {{ 0,-1, 0}, 100.0f},
        {{ 0, 0, 1}, 100.0f},
        {{ 0, 0,-1}, 100.0f},
    };

    std::vector<ECS::EntityHandle> entities;
    tlas.TraverseFrustum(Mathematics::WorldPosition{}, planes, {}, [&](const TlasInstance& inst) {
        entities.push_back(inst.Entity);
    });
    std::sort(entities.begin(), entities.end());

    // Entities at x=-1024, 0, 1024 (sectors -1, 0, 1) are inside. Entities
    // at x=-2048 and x=2048 are outside — their AABBs (halfExtent 0.5)
    // don't intersect the frustum.
    ASSERT_EQ(entities.size(), 3u);
    EXPECT_EQ(entities[0], MakeHandle(101u));  // x = -1024
    EXPECT_EQ(entities[1], MakeHandle(102u));  // x =     0
    EXPECT_EQ(entities[2], MakeHandle(103u));  // x =  1024
}

// 3. Picker keeps finding an entity through several SyncFromRecords calls
//    that each move it across a sector boundary. Mimics dragging an entity
//    through the world and clicking on it after each frame.
TEST_F(MeshPickingIntegrationFixture, PickerFollowsEntityAcrossSectorMigrations)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(42);

    auto pickAt = [&](float32 x) -> bool {
        Mathematics::Ray3D ray;
        ray.origin    = {x, -10.0f, 0.0f};
        ray.direction = { 0.0f,  1.0f, 0.0f};
        bool hit = false;
        tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
            if (inst.Entity == e) hit = true;
            return false;
        });
        return hit;
    };

    // Walk the entity across the plane x = 512 in steps bigger than the
    // 102.4 m hysteresis, so each frame's replica set follows it.
    for (uint32 frame = 1u; frame <= 5u; ++frame)
    {
        const float32 x = -512.0f + 204.8f * static_cast<float32>(frame);  // -307.2, ..., 512
        tlas.SyncFromRecords(std::vector{
            MakeRecord(e, {x, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0xFFFFFFFFu, frame)
        });
        EXPECT_TRUE(pickAt(x)) << "frame " << frame << " x=" << x;
    }
}


// 5. Two ECS Worlds each have their own SceneTlas. A pick query in one
//    world must not see entities in the other.
TEST_F(MeshPickingIntegrationFixture, PerWorldTlasIsolation)
{
    ECS::World worldA;
    ECS::World worldB;
    auto& tlasA = GetSceneTlas(worldA);
    auto& tlasB = GetSceneTlas(worldB);

    auto eA = MakeHandle(1);
    auto eB = MakeHandle(2);
    tlasA.SyncFromRecords(std::vector{ MakeRecord(eA, {0.0f, 0.0f, 0.0f}) });
    tlasB.SyncFromRecords(std::vector{ MakeRecord(eB, {0.0f, 0.0f, 0.0f}) });

    Mathematics::Ray3D ray;
    ray.origin    = {0.0f, -10.0f, 0.0f};
    ray.direction = {0.0f,   1.0f, 0.0f};

    std::vector<ECS::EntityHandle> hitsA, hitsB;
    tlasA.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
        hitsA.push_back(inst.Entity); return true;
    });
    tlasB.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
        hitsB.push_back(inst.Entity); return true;
    });

    ASSERT_EQ(hitsA.size(), 1u);
    ASSERT_EQ(hitsB.size(), 1u);
    EXPECT_EQ(hitsA[0], eA);
    EXPECT_EQ(hitsB[0], eB);
}

// A World constructed at a destroyed World's address gets its own empty TLAS:
// the registry keys on the never-reused World id, not the address.
TEST_F(MeshPickingIntegrationFixture, WorldAtReusedAddressDoesNotInheritTlas)
{
    std::optional<ECS::World> world;
    world.emplace();
    const ECS::World* firstAddress = &*world;
    auto e = MakeHandle(1);
    GetSceneTlas(*world).SyncFromRecords(std::vector{ MakeRecord(e, {0.0f, 0.0f, 0.0f}) });
    ASSERT_TRUE(GetSceneTlas(*world).Contains(e));

    world.reset();
    world.emplace();
    ASSERT_EQ(&*world, firstAddress);
    EXPECT_FALSE(GetSceneTlas(*world).Contains(e));
    EXPECT_TRUE(GetSceneTlas(*world).IsEmpty());
}

// 6. Boundsless entity (no LocalBounds) should still be pickable via the
//    default unit-cube fallback. Mirrors PrimitiveGenerator's path for
//    Sphere/Plane primitives that don't carry LocalBounds.
TEST_F(MeshPickingIntegrationFixture, BoundlessEntityPickableViaDefaultBox)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(13);
    auto rec = MakeRecord(e, {0.0f, 0.0f, 0.0f});
    rec.hasBounds = false;  // no LocalBounds — exercises the fallback
    tlas.SyncFromRecords(std::vector{rec});

    Mathematics::Ray3D ray;
    ray.origin    = {0.0f, -10.0f, 0.0f};
    ray.direction = {0.0f,   1.0f, 0.0f};
    bool hit = false;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
        hit = (inst.Entity == e);
        return false;
    });
    EXPECT_TRUE(hit);
}

// 7. Hot-reload-style bounds change: a record's LocalBounds shrinks
//    between syncs (e.g. a glb reload that updated the mesh AABB).
//    The TLAS should pick up the new bounds on the next Sync; a ray
//    aimed at the OLD bounds' edge (now outside the new bounds)
//    should miss.
TEST_F(MeshPickingIntegrationFixture, BoundsShrinkAfterReloadIsRespected)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(99);

    // Frame 1: large bounds (5x5x5 halfExtents).
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {0.0f, 0.0f, 0.0f}, {5.0f, 5.0f, 5.0f}, 0xFFFFFFFFu, 1u)
    });

    // Ray at x=4 hits because bounds extend to x=5.
    Mathematics::Ray3D ray;
    ray.origin    = {4.0f, -10.0f, 0.0f};
    ray.direction = {0.0f,   1.0f, 0.0f};
    bool hit1 = false;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        hit1 = true; return false;
    });
    EXPECT_TRUE(hit1);

    // Frame 2: bounds shrink (1x1x1 halfExtents). Version bump signals
    // movement; the AABB compare in ReconcileFromRecords also catches
    // the shrink.
    tlas.SyncFromRecords(std::vector{
        MakeRecord(e, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, 0xFFFFFFFFu, 2u)
    });

    // Same ray at x=4 should now miss (bounds end at x=1).
    bool hit2 = false;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        hit2 = true; return false;
    });
    EXPECT_FALSE(hit2);

    // Ray at x=0.5 (inside the new bounds) still hits.
    ray.origin = {0.5f, -10.0f, 0.0f};
    bool hit3 = false;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        hit3 = true; return false;
    });
    EXPECT_TRUE(hit3);
}

// 8. Continuous motion across many syncs: entity translates 51.2 m/frame
//    for 100 frames across five sector planes, exercising hysteresis
//    (102.4 m). Verifies the picker keeps finding it without state drift.
TEST_F(MeshPickingIntegrationFixture, ContinuousMotionTracksWithoutLosingEntity)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(55);

    for (uint32 frame = 1u; frame <= 100u; ++frame)
    {
        const float32 x = -512.0f + 51.2f * static_cast<float32>(frame);  // -460.8 ... 4608
        tlas.SyncFromRecords(std::vector{
            MakeRecord(e, {x, 0.0f, 0.0f}, {40.0f, 0.4f, 0.4f}, 0xFFFFFFFFu, frame)
        });

        Mathematics::Ray3D ray;
        ray.origin    = {x, -10.0f, 0.0f};
        ray.direction = {0.0f, 1.0f, 0.0f};
        bool hit = false;
        tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance& inst, float32, float32) {
            if (inst.Entity == e) hit = true;
            return false;
        });
        ASSERT_TRUE(hit) << "lost entity at frame " << frame << " x=" << x;
    }

    // Final state: still exactly one entity tracked.
    EXPECT_EQ(tlas.InstanceCount(), 1u);
}

// 9. Layer mask filtering through a multi-sector traversal: entities split
//    across two layers, mask selects one. Verifies layer-mask propagation
//    survives sector replication + cross-sector dedup.
TEST_F(MeshPickingIntegrationFixture, LayerMaskFiltersAcrossSectors)
{
    ECS::World world;
    SceneTlas tlas;

    auto a = MakeHandle(1);  // layer 0x1, sector 0
    auto b = MakeHandle(2);  // layer 0x2, sector 2
    auto c = MakeHandle(3);  // layer 0x1, sector 4
    tlas.SyncFromRecords(std::vector{
        MakeRecord(a, {-300.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0x1u),
        MakeRecord(b, {1740.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0x2u),
        MakeRecord(c, {3790.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0x1u),
    });

    Mathematics::Ray3D ray;
    ray.origin    = {-500.0f, 0.0f, 0.0f};
    ray.direction = {1.0f, 0.0f, 0.0f};
    TraverseRayOptions opts;
    opts.LayerMask = GameEngine::Rendering::RenderLayerMask::Default();  // only entities on layer 0

    std::vector<ECS::EntityHandle> entities;
    tlas.TraverseRay(ToWorldRay(ray), opts, [&](const TlasInstance& inst, float32, float32) {
        entities.push_back(inst.Entity);
        return true;
    });
    ASSERT_EQ(entities.size(), 2u);
    EXPECT_EQ(entities[0], a);
    EXPECT_EQ(entities[1], c);
}

// 10. Despawn while picking: entity removed, picker no longer finds it.
//     Tests the despawn path in ReconcileFromRecords cleans both
//     EntityToSectors and the per-sector EntityToLeaf.
TEST_F(MeshPickingIntegrationFixture, DespawnedEntityNoLongerPickable)
{
    ECS::World world;
    SceneTlas tlas;

    auto e = MakeHandle(8);
    tlas.SyncFromRecords(std::vector{ MakeRecord(e, {0.0f, 0.0f, 0.0f}) });
    EXPECT_TRUE(tlas.Contains(e));

    tlas.SyncFromRecords(
        std::vector<RenderExtractionSystem::WorldRenderableRecord>{});
    EXPECT_FALSE(tlas.Contains(e));

    Mathematics::Ray3D ray;
    ray.origin    = {0.0f, -10.0f, 0.0f};
    ray.direction = {0.0f,   1.0f, 0.0f};
    bool hit = false;
    tlas.TraverseRay(ToWorldRay(ray), {}, [&](const TlasInstance&, float32, float32) {
        hit = true; return false;
    });
    EXPECT_FALSE(hit);
}

// ---- Shared real-entity helpers ----------------------------------------

namespace
{

// Create a real ECS entity carrying the components the TLAS's record gather
// and the refit read: WorldTransform (identity + translation,
// Version 1), an enabled MeshRenderer, and a LocalBounds box.
ECS::EntityHandle MakeRealEntity(ECS::World& world,
                                 const Mathematics::Vector3& pos,
                                 const Mathematics::Vector3& halfExtents = {0.5f, 0.5f, 0.5f})
{
    // Immediate variants so the components are attached synchronously (the
    // default AddComponent defers to a command buffer that only flushes at a
    // frame sync point, which these tests never reach).
    ECS::EntityHandle e = world.CreateEntity();

    Components::WorldTransform wt{};  // the basis defaults to identity
    wt.Position = Mathematics::WorldPosition::FromVector3(pos);
    wt.Version = 1u;
    world.AddComponentImmediate<Components::WorldTransform>(e, wt);

    Components::MeshRenderer mr{};
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::All();
    world.AddComponentImmediate<Components::MeshRenderer>(e, mr);

    Components::LocalBounds lb{};
    lb.Box.center = {0.0f, 0.0f, 0.0f};
    lb.Box.halfExtents = halfExtents;
    world.AddComponentImmediate<Components::LocalBounds>(e, lb);

    return e;
}

// Move a live entity's WorldTransform translation and bump its Version so the
// refit path treats it as a mover. Does not touch the structural version.
// Uses the direct-writer contract helper (Components/TransformDirtyFeed.h):
// on feed-subscribed worlds the move also lands in the dirty feed, exactly
// like the production in-place writers.
void MoveEntity(ECS::World& world, ECS::EntityHandle e, const Mathematics::Vector3& pos)
{
    auto* wt = world.GetComponentForWrite<Components::WorldTransform>(e);
    ASSERT_NE(wt, nullptr);
    wt->Position = Mathematics::WorldPosition::FromVector3(pos);
    Components::BumpWorldTransform(world, e, *wt);
}

// Gather WorldRenderableRecords for every renderable entity in the world —
// the same shape RequestCurrent's reconcile gathers.
std::vector<RenderExtractionSystem::WorldRenderableRecord> GatherRecords(ECS::World& world)
{
    std::vector<RenderExtractionSystem::WorldRenderableRecord> records;
    using namespace GameEngine::ECS;
    world.Query<Read<Components::WorldTransform>, Read<Components::MeshRenderer>,
                Optional<Components::LocalBounds>>()
        .Each([&](EntityHandle h, const Components::WorldTransform& wt,
                  const Components::MeshRenderer& mr, const Components::LocalBounds* lb) {
            RenderExtractionSystem::WorldRenderableRecord rec{};
            rec.entity         = h;
            rec.worldTransform = wt;
            rec.meshRenderer   = mr;
            rec.hasBounds      = lb != nullptr;
            if (lb) rec.bounds = *lb;
            records.push_back(rec);
        });
    return records;
}

// How many times the cube with half size `halfSize` around `center` visits `e`.
int CubeHitCount(const SceneTlas& tlas, const Mathematics::Vector3& center,
                 float32 halfSize, ECS::EntityHandle e)
{
    int hits = 0;
    tlas.TraverseFrustum(Mathematics::WorldPosition{}, CubePlanes(center, halfSize), {}, [&](const TlasInstance& inst) {
        if (inst.Entity == e) ++hits;
    });
    return hits;
}

}  // anon

// ---- RequestCurrent: the tree brought current on demand -------------------
//
// No system keeps the TLAS current; a consumer asks. These drive
// RequestCurrent against a real ECS world: a world without a job system runs
// the work inline (Ready on return), a world with one runs it as a job.

class SceneTlasRequestFixture : public ::testing::Test
{
protected:
    void TearDown() override { ClearAllSceneTlasForTesting(); }
};

namespace
{

// Occupies a one-worker pool's only worker until released, so a job
// submitted behind it stays in flight until the blocker is released or the
// main thread joins that job itself.
class WorkerBlocker
{
public:
    explicit WorkerBlocker(JobSystem::WorkStealingThreadPool& pool) : m_Pool(pool)
    {
        m_Pool.Run([this]
        {
            m_Started.store(true, std::memory_order_release);
            while (!m_Released.load(std::memory_order_acquire))
                std::this_thread::yield();
        }, m_Counter);
        while (!m_Started.load(std::memory_order_acquire))
            std::this_thread::yield();
    }
    ~WorkerBlocker() { Release(); }
    WorkerBlocker(const WorkerBlocker&) = delete;
    WorkerBlocker& operator=(const WorkerBlocker&) = delete;

    void Release()
    {
        m_Released.store(true, std::memory_order_release);
        m_Pool.Wait(m_Counter);
    }

private:
    JobSystem::WorkStealingThreadPool& m_Pool;
    JobSystem::JobCounter m_Counter;
    std::atomic<bool> m_Started{false};
    std::atomic<bool> m_Released{false};
};

void WaitUntilNoWorkInFlight(const SceneTlas& tlas)
{
    while (tlas.IsWorkInFlightForTesting())
        std::this_thread::yield();
}

// Every entity the cube with half size `halfSize` around `center` touches, sorted by id.
std::vector<ECS::EntityHandle> EntitiesNear(const SceneTlas& tlas, const Mathematics::Vector3& center, float32 halfSize)
{
    std::vector<ECS::EntityHandle> ids;
    tlas.TraverseFrustum(Mathematics::WorldPosition{}, CubePlanes(center, halfSize), {},
                         [&ids](const TlasInstance& inst) { ids.push_back(inst.Entity); });
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

} // namespace

// The first request reconciles (it inserts the leaves); requests that find
// nothing changed do no work at all.
TEST_F(SceneTlasRequestFixture, FirstRequestReconcilesAndIdleRequestsDoNothing)
{
    ECS::World world;
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);

    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_TRUE(tlas.Contains(e));
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    const uint64 refits = tlas.GetRefitLeafCountForTesting();

    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    EXPECT_EQ(tlas.GetRefitLeafCountForTesting(), refits);
}

// The version goes up when the tree changes and holds while it does not.
TEST_F(SceneTlasRequestFixture, VersionChangesOnlyWithTheTree)
{
    ECS::World world;
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 reconciled = tlas.Version();
    EXPECT_NE(reconciled, 0u) << "the first reconcile did not change the version";

    for (int i = 0; i < 3; ++i)
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.Version(), reconciled) << "an idle request changed the version";

    MoveEntity(world, e, {6.0f, 0.0f, 0.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 refit = tlas.Version();
    EXPECT_GT(refit, reconciled) << "a refit did not change the version";

    MakeRealEntity(world, {20.0f, 0.0f, 0.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_GT(tlas.Version(), refit) << "a reconcile did not change the version";
}

// The S1 counter: movers do no TLAS work until a request, however many
// frames they move; the first request then refits each moved leaf once.
// Every leaf in the tree moved.
TEST_F(SceneTlasRequestFixture, MovedLeavesRefitOnceAtTheNextRequest)
{
    constexpr int kMovers = 50;
    constexpr int kFrames = 5;
    ECS::World world;
    std::vector<ECS::EntityHandle> movers;
    for (int i = 0; i < kMovers; ++i)
        movers.push_back(MakeRealEntity(world, {2.0f * static_cast<float32>(i), 0.0f, 0.0f}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 refitsBefore = tlas.GetRefitLeafCountForTesting();

    for (int frame = 1; frame <= kFrames; ++frame)
        for (int i = 0; i < kMovers; ++i)
            MoveEntity(world, movers[i], {2.0f * static_cast<float32>(i), static_cast<float32>(frame), 0.0f});
    EXPECT_EQ(tlas.GetRefitLeafCountForTesting(), refitsBefore) << "the TLAS worked without a request";

    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetRefitLeafCountForTesting(), refitsBefore + tlas.GetLeafCountForTesting());
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    for (int i = 0; i < kMovers; ++i)
        EXPECT_EQ(CubeHitCount(tlas, {2.0f * static_cast<float32>(i), static_cast<float32>(kFrames), 0.0f}, 0.6f,
                               movers[i]), 1) << "mover " << i;
}

// A spawn and a despawn between requests are reconciled at the next one.
TEST_F(SceneTlasRequestFixture, StructuralChangesReconcileAtTheNextRequest)
{
    ECS::World world;
    auto a = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    auto b = MakeRealEntity(world, {20.0f, 0.0f, 0.0f});
    world.DestroyEntityImmediate(a);
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 2u);
    EXPECT_FALSE(tlas.Contains(a));
    EXPECT_EQ(CubeHitCount(tlas, {20.0f, 0.0f, 0.0f}, 1.0f, b), 1);
}

// A refit that moves an entity into a sector it has no replica in is
// followed by a reconcile before the tree reports Ready: no stale replica,
// found at the new position only.
TEST_F(SceneTlasRequestFixture, SectorCrossingIsReconciledBeforeReady)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {-300.0f, 0.0f, 0.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    MoveEntity(world, e, {1024.0f, 0.0f, 0.0f}); // sector (1,0,0)
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 2u);
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_EQ(CubeHitCount(tlas, {1024.0f, 0.0f, 0.0f}, 2.0f, e), 1);
    EXPECT_EQ(CubeHitCount(tlas, {-300.0f, 0.0f, 0.0f}, 2.0f, e), 0);
}

// A refit that moves a box 1.6 m into a sector that it did not overlap, under the hysteresis, is
// followed by a reconcile before Ready: the new sector gets its leaf, and the old one keeps its leaf.
TEST_F(SceneTlasRequestFixture, AShortCrossingUnderTheHysteresisIsReconciledBeforeReady)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {1534.0f, 10.0f, 10.0f}, {1.0f, 0.5f, 0.5f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(tlas.GetLeafCountForTesting(), 1u);

    MoveEntity(world, e, {1535.6f, 10.0f, 10.0f});
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 2u);
    EXPECT_EQ(tlas.GetLeafCountForTesting(), 2u);
}

// A box over 64 sectors that a refit moves is found at its new place, with no reconcile.
TEST_F(SceneTlasRequestFixture, AnOversizeBoxMovedByARefitIsFoundAtItsNewPlace)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {0.0f, 0.0f, 0.0f}, {4600.0f, 0.5f, 4600.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(EntitiesNear(tlas, {0.0f, 0.0f, 0.0f}, 1.0f), std::vector<ECS::EntityHandle>{e});

    MoveEntity(world, e, {0.0f, 100.0f, 0.0f});
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    EXPECT_TRUE(EntitiesNear(tlas, {0.0f, 0.0f, 0.0f}, 1.0f).empty());
    EXPECT_EQ(EntitiesNear(tlas, {0.0f, 100.0f, 0.0f}, 1.0f), std::vector<ECS::EntityHandle>{e});
}

// The same for a short move, inside the hysteresis band: the refit that
// takes an entity into a sector it has no replica in is followed by a
// reconcile before Ready, and a cube that touches only that sector finds it.
TEST_F(SceneTlasRequestFixture, AShortMoveIntoASectorWithNoReplicaIsReconciledBeforeReady)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {1537.0f, 10.0f, 10.0f}); // sector (2,0,0)
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    MoveEntity(world, e, {1535.0f, 10.0f, 10.0f}); // sector (1,0,0), 2 m away: the band is 102.4 m
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 2u);
    EXPECT_EQ(CubeHitCount(tlas, {1535.0f, 10.0f, 10.0f}, 0.6f, e), 1);
}

// A replica set that grows inside the band stays in (Z, Y, X) order: a later
// box over the same two sectors, out of the band, matches it and asks for no
// reconcile.
TEST_F(SceneTlasRequestFixture, AReplicaSetThatGrewInsideTheBandMatchesTheSameSectorsLater)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {511.0f, 10.0f, 10.0f}, {0.1f, 0.1f, 0.1f}); // sector (0,0,0)
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    MoveEntity(world, e, {513.0f, 10.0f, 10.0f}); // into (1,0,0), inside the band
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(tlas.GetReconcileCountForTesting(), 2u);

    MoveEntity(world, e, {512.0f, 120.0f, 10.0f}); // over x = 512, 110 m up: out of the band
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 2u);
}

// A LocalBounds write (a mesh reload republishes it; so does an edit) is
// reflected at the next request, though no transform moved.
TEST_F(SceneTlasRequestFixture, LocalBoundsWriteIsReflectedAtTheNextRequest)
{
    ECS::World world;
    auto e = MakeRealEntity(world, {0.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(CubeHitCount(tlas, {4.0f, 0.0f, 0.0f}, 0.5f, e), 0);

    world.GetComponentForWrite<Components::LocalBounds>(e)->Box.halfExtents = {5.0f, 0.5f, 0.5f};
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(CubeHitCount(tlas, {4.0f, 0.0f, 0.0f}, 0.5f, e), 1)
        << "the grown bounds were not re-read";
}

// An undo-style byte restore rewinds the transform's Version; the leaf keys
// on inequality, so it is refit back to the restored pose.
TEST_F(SceneTlasRequestFixture, UndoStyleRestoreIsRefit)
{
    ECS::World world;
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    std::vector<uint8_t> original;
    ASSERT_TRUE(world.CaptureComponentBytes(e, ECS::GetComponentTypeId<Components::WorldTransform>(), original));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    MoveEntity(world, e, {15.0f, 0.0f, 0.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_TRUE(world.ApplyComponentBytesImmediate(e, ECS::GetComponentTypeId<Components::WorldTransform>(),
                                                   original));
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(CubeHitCount(tlas, {5.0f, 0.0f, 0.0f}, 1.0f, e), 1);
    EXPECT_EQ(CubeHitCount(tlas, {15.0f, 0.0f, 0.0f}, 1.0f, e), 0);
}

// On a world with a job system the work runs as a job: the request returns
// Updating, a second request starts no more work while it is in flight, and
// the tree is Ready once the job is done.
TEST_F(SceneTlasRequestFixture, RequestOnAPoolRunsAsAJobAndStartsNoMoreWhileInFlight)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.WaitCurrent(world);
    const uint64 refitsBefore = tlas.GetRefitLeafCountForTesting();

    MoveEntity(world, e, {15.0f, 0.0f, 0.0f});
    {
        WorkerBlocker blocker(pool);
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating);
        EXPECT_TRUE(tlas.IsWorkInFlightForTesting());
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating);
    }
    WaitUntilNoWorkInFlight(tlas);
    EXPECT_EQ(tlas.GetRefitLeafCountForTesting(), refitsBefore + tlas.GetLeafCountForTesting())
        << "the second request started more work (one entity: its replica leaves, once)";
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(CubeHitCount(tlas, {15.0f, 0.0f, 0.0f}, 1.0f, e), 1);
}

// The job reads only the snapshot the request took: a write made while the
// job is queued does not reach the tree until the next request.
TEST_F(SceneTlasRequestFixture, TheJobReadsOnlyItsSnapshot)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.WaitCurrent(world);

    MoveEntity(world, e, {15.0f, 0.0f, 0.0f});
    {
        WorkerBlocker blocker(pool);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating);
        MoveEntity(world, e, {25.0f, 0.0f, 0.0f}); // after the snapshot
    }
    WaitUntilNoWorkInFlight(tlas);
    EXPECT_EQ(CubeHitCount(tlas, {15.0f, 0.0f, 0.0f}, 1.0f, e), 1) << "the job did not use its snapshot";
    EXPECT_EQ(CubeHitCount(tlas, {25.0f, 0.0f, 0.0f}, 1.0f, e), 0) << "the job read the live world";

    tlas.WaitCurrent(world);
    EXPECT_EQ(CubeHitCount(tlas, {25.0f, 0.0f, 0.0f}, 1.0f, e), 1);
}

#if GE_DEBUG_INSTRUMENTATION
namespace
{
std::atomic<uint32> s_RunForkPoints{0};

void CountRunForkPoint(JobSystem::WorkStealingThreadPool::TaggedJobPoint)
{
    s_RunForkPoints.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

// A request's work is a Submit task, never a Run fork. Every Run unit runs
// through a queue visit, and the pool's tagged-job hook counts each point
// that a visit, a waiter or a Run reaches.
TEST_F(SceneTlasRequestFixture, ARequestPublishesItsWorkAsAPolledTaskNotAsARunFork)
{
    s_RunForkPoints.store(0, std::memory_order_relaxed);
    JobSystem::WorkStealingThreadPool::SetTaggedJobHookForTests(&CountRunForkPoint);
    {
        JobSystem::WorkStealingThreadPool pool(2);
        ECS::World world;
        world.SetJobSystem(&pool);
        auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
        SceneTlas tlas;
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating); // the reconcile
        WaitUntilNoWorkInFlight(tlas);
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

        MoveEntity(world, e, {15.0f, 0.0f, 0.0f});
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating); // the refit
        WaitUntilNoWorkInFlight(tlas);
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        EXPECT_EQ(CubeHitCount(tlas, {15.0f, 0.0f, 0.0f}, 1.0f, e), 1);
    } // the pool joins its workers: every point its threads reached has been counted
    JobSystem::WorkStealingThreadPool::SetTaggedJobHookForTests(nullptr);
    EXPECT_EQ(s_RunForkPoints.load(std::memory_order_relaxed), 0u) << "the request's work ran as a Run fork";
}
#endif

// WaitCurrent runs work queued behind the busy only worker on the calling
// thread. The refit counts as done, so no reconcile follows it.
TEST_F(SceneTlasRequestFixture, WaitCurrentRunsWorkQueuedBehindABusyWorkerOnTheCallingThread)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.WaitCurrent(world);

    MoveEntity(world, e, {15.0f, 0.0f, 0.0f});
    WorkerBlocker blocker(pool);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating);
    tlas.WaitCurrent(world);
    EXPECT_FALSE(tlas.IsWorkInFlightForTesting());
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u) << "the joined refit was redone as a reconcile";
    EXPECT_EQ(CubeHitCount(tlas, {15.0f, 0.0f, 0.0f}, 1.0f, e), 1);
}

// Destroying the TLAS (a world released, the engine shutting down) while its
// work is still queued behind a busy worker does not wait for a worker.
TEST_F(SceneTlasRequestFixture, DestroyingWithWorkQueuedBehindABusyWorkerDoesNotWaitForAWorker)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    WorkerBlocker blocker(pool);
    {
        SceneTlas tlas;
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating);
        ASSERT_TRUE(tlas.IsWorkInFlightForTesting());
    }
}

// A pool that has shut down takes no more tasks: the request runs its work on
// the calling thread and the tree is ready on return, for the reconcile and
// for the refit.
TEST_F(SceneTlasRequestFixture, ARequestOnAShutDownPoolRunsItsWorkInline)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas tlas;
    pool.Shutdown();

    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(CubeHitCount(tlas, {5.0f, 0.0f, 0.0f}, 1.0f, e), 1);
    MoveEntity(world, e, {15.0f, 0.0f, 0.0f});
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(CubeHitCount(tlas, {15.0f, 0.0f, 0.0f}, 1.0f, e), 1);
}

// The shutdown drain cancels a queued refit; the next request reconciles and
// the tree answers for the move. Shutdown joins the held worker, so it runs on
// its own thread while the main thread releases the blocker.
TEST_F(SceneTlasRequestFixture, ARefitCancelledByShutdownIsReconciledAtTheNextRequest)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas tlas;
    tlas.WaitCurrent(world);
    ASSERT_EQ(tlas.GetReconcileCountForTesting(), 1u);

    MoveEntity(world, e, {15.0f, 0.0f, 0.0f});
    WorkerBlocker blocker(pool);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating);
    std::thread shutter([&pool] { pool.Shutdown(); });
    while (!pool.IsShuttingDown())
        std::this_thread::yield();
    blocker.Release();
    shutter.join();

    EXPECT_FALSE(tlas.IsWorkInFlightForTesting());
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 2u) << "the cancelled refit was not followed by a reconcile";
    EXPECT_EQ(CubeHitCount(tlas, {15.0f, 0.0f, 0.0f}, 1.0f, e), 1) << "the tree misses the move";
    EXPECT_EQ(CubeHitCount(tlas, {5.0f, 0.0f, 0.0f}, 1.0f, e), 0);
}

// I5: answers after on-demand requests equal a reference reconciled from
// every renderable each frame, across random motion, a spawn and a despawn
// between requests: every live entity at its current position, and every
// probe of a grid over the field. The field stays inside one sector, so the
// replica sets never change: near a sector plane the reconcile's replica
// hysteresis makes an incremental tree differ from a fresh one whatever the
// cadence (SectorCrossingIsReconciledBeforeReady covers crossings).
TEST_F(SceneTlasRequestFixture, OnDemandAnswersMatchAReferenceReconciledEveryFrame)
{
    constexpr int kEntities = 300;
    constexpr int kFrames = 12;
    std::mt19937 rng(3355u);
    std::uniform_real_distribution<float32> coord(10.0f, 290.0f);
    std::uniform_int_distribution<int> pick(0, kEntities - 1);
    std::uniform_real_distribution<float32> jitter(-3.0f, 3.0f);
    ECS::World world;
    std::vector<ECS::EntityHandle> entities;
    for (int i = 0; i < kEntities; ++i)
        entities.push_back(MakeRealEntity(world, {coord(rng), 0.0f, coord(rng)}));
    SceneTlas& onDemand = GetSceneTlas(world);
    SceneTlas reference;

    for (int frame = 0; frame < kFrames; ++frame)
    {
        // Most of the field moves a few meters, so every chunk holds movers
        // and the requests between structural changes are pure refits.
        for (int m = 0; m < kEntities / 2; ++m)
        {
            const ECS::EntityHandle e = entities[pick(rng)];
            if (!world.IsValid(e))
                continue;
            const Mathematics::Vector3 at =
                world.GetComponent<Components::WorldTransform>(e)->GetPosition() - Mathematics::WorldPosition{};
            MoveEntity(world, e, {at.x + jitter(rng), 0.0f, at.z + jitter(rng)});
        }
        if (frame == 7)
        {
            if (const ECS::EntityHandle victim = entities[pick(rng)]; world.IsValid(victim))
                world.DestroyEntityImmediate(victim);
            entities.push_back(MakeRealEntity(world, {coord(rng), 0.0f, coord(rng)}));
        }
        reference.SyncFromRecords(GatherRecords(world));
        if (frame % 3 != 2)
            continue; // the on-demand tree is asked every third frame only: frames 2 (its first
                      // request, a reconcile), 5 (refit), 8 (reconcile after frame 7's spawn), 11 (refit)
        ASSERT_EQ(onDemand.RequestCurrent(world), SceneTlas::Readiness::Ready);
        for (const ECS::EntityHandle e : entities)
        {
            if (!world.IsValid(e))
                continue;
            const Mathematics::Vector3 at =
                world.GetComponent<Components::WorldTransform>(e)->GetPosition() - Mathematics::WorldPosition{};
            ASSERT_EQ(CubeHitCount(onDemand, at, 0.25f, e) > 0, CubeHitCount(reference, at, 0.25f, e) > 0)
                << "frame " << frame << " entity " << e.ToString() << " at its current position";
        }
        for (float32 x = 0.0f; x <= 300.0f; x += 25.0f)
            for (float32 z = 0.0f; z <= 300.0f; z += 25.0f)
                ASSERT_EQ(EntitiesNear(onDemand, {x, 0.0f, z}, 14.0f), EntitiesNear(reference, {x, 0.0f, z}, 14.0f))
                    << "frame " << frame << " probe (" << x << ", " << z << ")";
    }
}

// Manual Release probe for the click (#3355 S1): after every one of 100,000
// renderables moved, the main thread's share of a request (the change query
// and the kick, which derives each mover's world bounds) and the job's refit,
// on a pool of the machine's hardware threads. Run in Release with
// --gtest_also_run_disabled_tests.
TEST_F(SceneTlasRequestFixture, DISABLED_RequestKickProbe)
{
    using Clock = std::chrono::steady_clock;
    constexpr int kEntities = 100'000;
    constexpr int kSide = 316;
    constexpr int kRepeats = 10;
    JobSystem::WorkStealingThreadPool pool(std::max(1u, std::thread::hardware_concurrency() - 1u));
    ECS::World world;
    world.SetJobSystem(&pool);
    std::vector<ECS::EntityHandle> entities;
    for (int i = 0; i < kEntities; ++i)
        entities.push_back(MakeRealEntity(world, {10.0f + static_cast<float32>(i % kSide),
                                                  0.0f, 10.0f + static_cast<float32>(i / kSide)}));
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.WaitCurrent(world);

    std::vector<double> kicks, jobs;
    for (int repeat = 0; repeat < kRepeats; ++repeat)
    {
        const float32 lift = 0.01f * static_cast<float32>(repeat + 1);
        for (int i = 0; i < kEntities; ++i)
            MoveEntity(world, entities[i], {10.0f + static_cast<float32>(i % kSide), lift,
                                            10.0f + static_cast<float32>(i / kSide)});
        const auto t0 = Clock::now();
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating);
        const auto t1 = Clock::now();
        WaitUntilNoWorkInFlight(tlas);
        const auto t2 = Clock::now();
        tlas.WaitCurrent(world);
        kicks.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        jobs.push_back(std::chrono::duration<double, std::milli>(t2 - t1).count());
    }
    std::sort(kicks.begin(), kicks.end());
    std::sort(jobs.begin(), jobs.end());
    std::printf("[RequestKickProbe] %d movers, %u workers: kick median %.3f ms (min %.3f, max %.3f); "
                "job median %.3f ms (min %.3f, max %.3f)\n",
                kEntities, static_cast<unsigned>(pool.GetWorkerCount()), kicks[kRepeats / 2], kicks.front(),
                kicks.back(), jobs[kRepeats / 2], jobs.front(), jobs.back());
}

#if !defined(NDEBUG)
// A WorldTransform written without a write grant (a raw pointer the change
// filter never saw) leaves a leaf stale; the debug validator on requests that
// find nothing changed reports it and reconciles.
TEST_F(SceneTlasRequestFixture, ValidatorReconcilesAWriteWithoutAGrant)
{
    ECS::World world;
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    auto* silent = const_cast<Components::WorldTransform*>(world.GetComponent<Components::WorldTransform>(e));
    silent->Position.X = 30.0;
    ++silent->Version;
    for (int i = 0; i < 64; ++i)
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 2u) << "the validator did not fire within 64 idle requests";
    EXPECT_EQ(CubeHitCount(tlas, {30.0f, 0.0f, 0.0f}, 1.0f, e), 1);
}

// Traversing while work is in flight is a defect, caught in dev builds.
TEST_F(SceneTlasRequestFixture, TraversalWhileWorkIsInFlightAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            GameEngine::TestUtils::SuppressCrtDialogsInDeathTestChild();
            JobSystem::WorkStealingThreadPool pool(1);
            ECS::World world;
            world.SetJobSystem(&pool);
            MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
            SceneTlas tlas;
            WorkerBlocker blocker(pool);
            tlas.RequestCurrent(world);
            tlas.TraverseFrustum(Mathematics::WorldPosition{}, CubePlanes({5.0f, 0.0f, 0.0f}, 1.0f), {},
                                 [](const TlasInstance&) {});
        },
        "traversed while work is in flight");
}
#endif

// ---- Dirty-feed lane (change-signaling §5 P2) ----------------------------

namespace
{

// Subscribe a test world to the WorldTransform dirty feed, mirroring the
// engine's primary-world bootstrap.
void EnableWorldTransformFeed(ECS::World& world)
{
    world.EnableComponentDirtyFeed(
        ECS::GetComponentTypeId<Components::WorldTransform>());
}

std::vector<ECS::EntityHandle> FeedSnapshot(ECS::World& world)
{
    std::vector<ECS::EntityHandle> out;
    world.GetComponentDirtyFeed().Snapshot(out);
    return out;
}


bool SnapshotContains(const std::vector<ECS::EntityHandle>& entries, ECS::EntityHandle e)
{
    return std::any_of(entries.begin(), entries.end(),
                       [&](ECS::EntityHandle entry) { return entry == e; });
}

}  // anon

// Direct SyncEntities tests: candidate lists are built by hand (from the
// world's dirty feed where the shape matters).
class SceneTlasFeedFixture : public ::testing::Test
{
protected:
    void TearDown() override { ClearAllSceneTlasForTesting(); }
};

// DupAndDeadEntries (§5.3): duplicate snapshot entries and handles of
// destroyed entities are harmless.
TEST_F(SceneTlasFeedFixture, SyncEntitiesToleratesDupsAndDeadEntries)
{
    ECS::World world;
    EnableWorldTransformFeed(world);

    SceneTlas tlas;
    auto e    = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    auto dead = MakeRealEntity(world, {50.0f, 0.0f, 0.0f});

    tlas.SyncFromRecords(GatherRecords(world));

    MoveEntity(world, e, {8.0f, 0.0f, 0.0f});
    world.DestroyEntityImmediate(dead);

    // Hand-built candidate list: dups, a dead handle, and a never-in-TLAS id.
    std::vector<ECS::EntityHandle> candidates{e, e, dead, e};
    const ECS::EntityHandle bogus = ECS::EntityHandle::FromBits(0xFFFFF0u);
    candidates.push_back(bogus);

    tlas.SyncEntities(world, candidates);
    EXPECT_EQ(CubeHitCount(tlas, {8.0f, 0.0f, 0.0f}, 1.0f, e), 1);
}

// Dedup correctness lock (refit S1.a, review F4): a same-window destroy +
// create that recycles the entity INDEX must not let the dedup stamp treat
// the new handle as a duplicate of the dead one — the stamp matches on the
// full 32-bit id (index + version), invariant I7. The window also carries
// dups of both handles and of an unrelated stable entity.
TEST_F(SceneTlasFeedFixture, SyncEntitiesDedupProcessesRecycledIndex)
{
    ECS::World world;
    EnableWorldTransformFeed(world);

    SceneTlas tlas;
    auto stable = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    auto doomed = MakeRealEntity(world, {20.0f, 0.0f, 0.0f});
    tlas.SyncFromRecords(GatherRecords(world));

    world.DestroyEntityImmediate(doomed);
    auto recycled = MakeRealEntity(world, {40.0f, 0.0f, 0.0f});
    ASSERT_EQ(recycled.Index, doomed.Index)
        << "freeIndices is LIFO; destroy+create should recycle the index";
    ASSERT_NE(recycled, doomed);

    // Reconcile so the recycled entity owns a leaf, then move both movers.
    tlas.SyncFromRecords(GatherRecords(world));
    MoveEntity(world, recycled, {45.0f, 0.0f, 0.0f});
    MoveEntity(world, stable, {8.0f, 0.0f, 0.0f});

    // F4 shape: the dead handle stamps the slot first; the recycled handle
    // (same index, new version) must still be processed, and later dups of
    // each are tolerated whichever id currently owns the slot.
    std::vector<ECS::EntityHandle> candidates{
        doomed, doomed, recycled, stable, recycled, doomed, stable};
    tlas.SyncEntities(world, candidates);

    EXPECT_EQ(CubeHitCount(tlas, {45.0f, 0.0f, 0.0f}, 1.5f, recycled), 1);
    EXPECT_EQ(CubeHitCount(tlas, {40.0f, 0.0f, 0.0f}, 1.5f, recycled), 0);
    EXPECT_EQ(CubeHitCount(tlas, {8.0f, 0.0f, 0.0f}, 1.5f, stable), 1);
    EXPECT_EQ(tlas.CountStaleLeavesForValidation(world), 0u);
}

// CleanFrameZeroRefits (§5.3): an empty candidate list refits nothing and
// flags nothing.
TEST_F(SceneTlasFeedFixture, SyncEntitiesEmptySnapshotIsZeroWork)
{
    ECS::World world;
    EnableWorldTransformFeed(world);

    SceneTlas tlas;
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    tlas.SyncFromRecords(GatherRecords(world));

    const auto result = tlas.SyncEntities(world, {});
    EXPECT_FALSE(result.NeedsReconcile);
    EXPECT_EQ(CubeHitCount(tlas, {5.0f, 0.0f, 0.0f}, 1.0f, e), 1);
}

// The shadow-validator primitive: a Version bump WITHOUT a feed entry (the
// A4/contract-violation freeze class) is detectable, and a subsequent
// candidate visit heals it.
TEST_F(SceneTlasFeedFixture, CountStaleLeavesDetectsSilentBump)
{
    ECS::World world;
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    GetSceneTlas(world).SyncFromRecords(GatherRecords(world));
    ASSERT_EQ(GetSceneTlas(world).CountStaleLeavesForValidation(world), 0u);

    // Contract violation on purpose: bare bump, no helper, no feed entry.
    {
        auto* wt = world.GetComponentForWrite<Components::WorldTransform>(e);
        ASSERT_NE(wt, nullptr);
        wt->Position.X = 9.0;
        ++wt->Version;
    }
    // Stale count is per replica LEAF: an entity whose bounds straddle
    // sector planes owns several replicas, all stale after one silent bump.
    EXPECT_GT(GetSceneTlas(world).CountStaleLeavesForValidation(world), 0u);

    const std::vector<ECS::EntityHandle> heal{e};
    GetSceneTlas(world).SyncEntities(world, heal);
    EXPECT_EQ(GetSceneTlas(world).CountStaleLeavesForValidation(world), 0u);
}

// ---- Feed cadence guard (SwapGenerationGuard, extraction-fusion S1) ------
//
// The engine tick swaps the feed once per frame whether or not this system
// runs; entries live for exactly two swaps (pending -> current -> gone). A
// disabled/throttled system therefore misses movers whose windows were
// discarded unseen. These tests drive the swap by hand to simulate the
// engine cadence around a paused or throttled consumer.

// ---- Parallel leaf refit (refit-arc S2) -----------------------------------
//
// These drive SceneTlas::SyncEntities with an explicit RefitExecution policy
// (the A5 seam) and a World-wired thread pool, so a genuine fork happens in
// this standalone host (which never initializes EngineCore's pool). The
// forced-chunk-count seam bypasses the auto-serial threshold so small
// in-process workloads still fork.

namespace
{

// Direct WorldTransform write + Version bump WITHOUT a feed emission —
// these tests hand-build their candidate windows, mirroring how the
// direct-API parity tests drive SyncEntities.
void NudgeEntity(ECS::World& world, ECS::EntityHandle e,
                 float32 dx, float32 dz)
{
    auto* wt = world.GetComponentForWrite<Components::WorldTransform>(e);
    ASSERT_NE(wt, nullptr);
    wt->Position.X += dx;
    wt->Position.Z += dz;
    ++wt->Version;
}

// Mixed multi-sector workload: a grid spanning six sectors on x and two on
// z, every 7th entity large enough to straddle a sector plane somewhere
// along its row (replicated leaves).
std::vector<ECS::EntityHandle> MakeParallelWorkload(ECS::World& world, int count)
{
    std::vector<ECS::EntityHandle> entities;
    entities.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        const float32 x = -2969.6f + 51.2f * static_cast<float32>(i % 100);
        const float32 z = -1740.8f + 71.68f * static_cast<float32>(i / 100);
        const bool straddler = (i % 7) == 0;
        const Mathematics::Vector3 halfExtents =
            straddler ? Mathematics::Vector3{122.88f, 20.48f, 122.88f}
                      : Mathematics::Vector3{10.24f, 10.24f, 10.24f};
        entities.push_back(MakeRealEntity(world, {x, 0.0f, z}, halfExtents));
    }
    return entities;
}

// Deterministic per-frame motion: most entities drift (some across sector
// planes), every third stays put so the Version gate sees clean skips.
void MoveWorkload(ECS::World& world,
                  const std::vector<ECS::EntityHandle>& entities,
                  int frame)
{
    for (std::size_t i = 0; i < entities.size(); ++i)
    {
        if ((i + static_cast<std::size_t>(frame)) % 3 == 0)
            continue;
        const float32 dx =
            ((i % 2) ? 1.0f : -1.0f) * (40.96f + 20.48f * static_cast<float32>(frame));
        const float32 dz =
            15.36f * static_cast<float32>((static_cast<std::size_t>(frame) + i) % 5);
        NudgeEntity(world, entities[i], dx, dz);
    }
}

// Candidate window shaped like the feed's double-buffered snapshot: every
// entity once, plus a re-delivered duplicate tail.
std::vector<ECS::EntityHandle> MakeCandidates(
    const std::vector<ECS::EntityHandle>& entities)
{
    std::vector<ECS::EntityHandle> candidates(entities.begin(), entities.end());
    for (std::size_t i = 0; i < entities.size(); i += 2)
        candidates.push_back(entities[i]);
    return candidates;
}

class SceneTlasParallelFixture : public ::testing::Test
{
protected:
    void TearDown() override { ClearAllSceneTlasForTesting(); }

    // Worker count pinned so the fork shape is machine-independent.
    JobSystem::WorkStealingThreadPool m_Pool{4};
};

}  // anon

// I3 parity lock: scripted multi-frame motion (movers, a mid-script spawn,
// sector crossings, replicated straddlers, dup-laden candidate windows)
// applied to two TLAS instances — one refit Serial, one Parallel with a
// forced fork — must produce memcmp-identical trees after every frame.
TEST_F(SceneTlasParallelFixture, ParallelRefitMatchesSerialByteIdentical)
{
    ECS::World world;
    world.SetJobSystem(&m_Pool);

    SceneTlas tlasSerial;
    SceneTlas tlasParallel;
    tlasParallel.SetParallelRefitChunkCountForTesting(5);  // force a genuine fork

    auto entities = MakeParallelWorkload(world, 300);
    auto records = GatherRecords(world);
    tlasSerial.SyncFromRecords(records);
    tlasParallel.SyncFromRecords(records);

    std::vector<uint8> snapSerial;
    std::vector<uint8> snapParallel;
    for (int frame = 0; frame < 6; ++frame)
    {
        MoveWorkload(world, entities, frame);
        if (frame == 3)
        {
            // Structural change mid-script: spawns stay on the reconcile
            // path in both lanes.
            entities.push_back(MakeRealEntity(world, {3584.0f, 0.0f, 3584.0f}));
            records = GatherRecords(world);
            tlasSerial.SyncFromRecords(records);
            tlasParallel.SyncFromRecords(records);
        }

        const auto candidates = MakeCandidates(entities);
        const auto rs = tlasSerial.SyncEntities(world, candidates, RefitExecution::Serial);
        const auto rp = tlasParallel.SyncEntities(world, candidates, RefitExecution::Parallel);
        EXPECT_EQ(rs.NeedsReconcile, rp.NeedsReconcile) << "frame " << frame;

        tlasSerial.SnapshotTreeForTesting(snapSerial);
        tlasParallel.SnapshotTreeForTesting(snapParallel);
        ASSERT_EQ(snapSerial.size(), snapParallel.size()) << "frame " << frame;
        ASSERT_EQ(std::memcmp(snapSerial.data(), snapParallel.data(), snapSerial.size()), 0)
            << "serial/parallel tree divergence at frame " << frame;

        if (rs.NeedsReconcile)
        {
            // Both lanes escalate identically; converge them like the
            // system's next tick would and continue the script.
            records = GatherRecords(world);
            tlasSerial.SyncFromRecords(records);
            tlasParallel.SyncFromRecords(records);
        }
    }

    EXPECT_GT(tlasParallel.GetParallelRefitForkCountForTesting(), 0u)
        << "parallel instance never actually forked — the lock proved nothing";
    EXPECT_EQ(tlasSerial.GetParallelRefitForkCountForTesting(), 0u);
}

// I2/F14 determinism: the same scripted workload replayed from scratch must
// produce bit-identical trees — five repetitions at a fixed chunk count,
// then varied chunk counts (1 = pinned serial) against the same reference.
TEST_F(SceneTlasParallelFixture, ParallelRefitDeterministicAcrossRuns)
{
    const uint32 chunkShapes[] = {3u, 3u, 3u, 3u, 3u, 1u, 2u, 4u, 8u};

    std::vector<uint8> reference;
    bool haveReference = false;
    for (const uint32 chunks : chunkShapes)
    {
        ECS::World world;
        world.SetJobSystem(&m_Pool);

        SceneTlas tlas;
        tlas.SetParallelRefitChunkCountForTesting(chunks);

        auto entities = MakeParallelWorkload(world, 250);
        tlas.SyncFromRecords(GatherRecords(world));
        for (int frame = 0; frame < 4; ++frame)
        {
            MoveWorkload(world, entities, frame);
            const auto candidates = MakeCandidates(entities);
            tlas.SyncEntities(world, candidates, RefitExecution::Parallel);
        }

        std::vector<uint8> snapshot;
        tlas.SnapshotTreeForTesting(snapshot);
        if (!haveReference)
        {
            reference = std::move(snapshot);
            haveReference = true;
            continue;
        }
        ASSERT_EQ(reference.size(), snapshot.size()) << "chunks=" << chunks;
        ASSERT_EQ(std::memcmp(reference.data(), snapshot.data(), reference.size()), 0)
            << "nondeterministic tree at chunks=" << chunks;
    }
}

// OR-reduce: a sector-crossing mover whose candidate lands in the LAST
// chunk still surfaces NeedsReconcile after the chunk-flag merge.
TEST_F(SceneTlasParallelFixture, ParallelSectorCrossingSetsNeedsReconcile)
{
    ECS::World world;
    world.SetJobSystem(&m_Pool);

    SceneTlas tlas;
    tlas.SetParallelRefitChunkCountForTesting(4);

    // 40 entities that stay well inside sector (0,0,0)...
    std::vector<ECS::EntityHandle> entities;
    for (int i = 0; i < 40; ++i)
        entities.push_back(MakeRealEntity(
            world, {2.0f + static_cast<float32>(i % 30), 0.0f, 10.0f},
            {0.4f, 0.4f, 0.4f}));
    // ...and one crosser created LAST, so with contiguous chunking it lands
    // in the final chunk.
    auto crosser = MakeRealEntity(world, {450.0f, 0.0f, 10.0f});
    entities.push_back(crosser);
    tlas.SyncFromRecords(GatherRecords(world));

    // A few in-sector movers so earlier chunks do real (non-crossing) work.
    for (int i = 0; i < 4; ++i)
        NudgeEntity(world, entities[static_cast<std::size_t>(i)], 0.5f, 0.25f);
    NudgeEntity(world, crosser, 130.0f, 0.0f);  // x=580: over the x=512 plane

    const auto result = tlas.SyncEntities(world, entities, RefitExecution::Parallel);
    EXPECT_TRUE(result.NeedsReconcile)
        << "crossing in the last chunk was lost by the OR-reduce";
    EXPECT_GT(tlas.GetParallelRefitForkCountForTesting(), 0u);
}

// A2 threshold: below kParallelRefitMinCandidates a Parallel-policy call
// with a live pool and no forced chunking never forks.
TEST_F(SceneTlasParallelFixture, ThresholdTakesSerialPath)
{
    ECS::World world;
    world.SetJobSystem(&m_Pool);

    SceneTlas tlas;
    auto entities = MakeParallelWorkload(world, 40);
    tlas.SyncFromRecords(GatherRecords(world));

    MoveWorkload(world, entities, 0);
    const std::vector<ECS::EntityHandle> candidates(entities.begin(), entities.end());
    tlas.SyncEntities(world, candidates, RefitExecution::Parallel);

    EXPECT_EQ(tlas.GetParallelRefitForkCountForTesting(), 0u);
    EXPECT_EQ(tlas.CountStaleLeavesForValidation(world), 0u);
}

// World job-system wiring lock: World::GetJobSystem() is the ONLY pool
// source for the refit — the engine-pool fallback ladder is deleted. An
// unwired world (null pool) driven through the system's feed lane with the
// fork armed must refit serially AND must never touch EngineCore: this host
// never initializes the engine, so IsInitialized() staying false keeps the
// pre-Init UB class (#400) dead — a reintroduced unconditional
// EngineCore::GetJobSystem() reach-in would dereference a null pool here.
TEST_F(SceneTlasParallelFixture, UnwiredWorldStaysSerialAndNeverTouchesEngineCore)
{
    ASSERT_FALSE(EngineCore::GetInstance().IsInitialized());

    ECS::World world;  // deliberately serial: no SetJobSystem
    ASSERT_EQ(world.GetJobSystem(), nullptr);

    auto entities = MakeParallelWorkload(world, 60);
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);  // inline reconcile

    // Arm the fork: with a pool this chunk count would force a genuine
    // parallel refit (it bypasses the auto-serial threshold) — from here the
    // missing pool is the only thing keeping the refit serial.
    tlas.SetParallelRefitChunkCountForTesting(4);
    const uint64 refitsBefore = tlas.GetRefitLeafCountForTesting();

    for (int frame = 0; frame < 3; ++frame)
    {
        // In-place movers (no structural change, no sector crossing: the
        // workload grid sits far from the ±1-unit nudges), so every request
        // takes the refit, not the reconcile.
        for (std::size_t i = 0; i < entities.size(); i += 5)
        {
            const Mathematics::Vector3 at =
                world.GetComponent<Components::WorldTransform>(entities[i])->GetPosition() - Mathematics::WorldPosition{};
            MoveEntity(world, entities[i], {at.x, 0.25f + 0.1f * static_cast<float32>(frame), at.z});
        }
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready) << "an unwired world runs inline";
        EXPECT_EQ(tlas.CountStaleLeavesForValidation(world), 0u);
    }

    EXPECT_EQ(tlas.GetParallelRefitForkCountForTesting(), 0u)
        << "an unwired world forked — World::GetJobSystem() must be the only pool source";
    EXPECT_GT(tlas.GetRefitLeafCountForTesting(), refitsBefore)
        << "the refit never ran — the fork lock proved nothing";
    ASSERT_FALSE(EngineCore::GetInstance().IsInitialized());
}
