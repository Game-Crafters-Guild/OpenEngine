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
#include "HangGuard.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "Core/Engine.h"  // EngineCore::IsInitialized — the never-touches-EngineCore lock only
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"  // World::AddComponent<T> bodies for real-entity tests
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"
#include "Memory/AllocationCountScope.h"
#include "Scene/SceneTlas.h"
#include "Scene/SceneTlasReader.h"
#include "../Source/SceneTlas/TlasInternal.h"
#include "WorkerBlocker.h"

namespace GameEngine::Scene
{

struct SceneTlasTestAccess
{
    static uint64 RefitScanCount(const SceneTlas& tlas) { return tlas.m_Impl->RefitScanCount; }
};

} // namespace GameEngine::Scene

namespace
{

using namespace GameEngine;
using namespace GameEngine::Scene;
using GameEngine::TestUtils::WorkerBlocker;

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

void ExpectOrderedSectorHits(const SceneTlas& tlas, const Mathematics::Ray3D& ray, const TraverseRayOptions& options)
{
    uint32 next = 1u;
    auto visit = [&next](const TlasInstance& inst, float32, float32) {
        EXPECT_EQ(inst.Entity, MakeHandle(next));
        next += next == 1u ? 2u : 1u;
        return true;
    };
    EXPECT_EQ(tlas.TraverseRay(ToWorldRay(ray), options, visit), 79u);
    EXPECT_EQ(next, 81u);
}

TEST_F(SceneTlasFixture, WarmSectorRaysKeepHitOrderAndAllocateNothing)
{
    ECS::World world;
    SceneTlas tlas;
    // Many hits in one sector, one of them ignored, plus an ignored oversize leaf.
    std::vector<RenderExtractionSystem::WorldRenderableRecord> records;
    for (uint32 i = 1; i <= 80; ++i)
        records.push_back(MakeRecord(MakeHandle(i), {8.0f, 8.0f, 2.0f * static_cast<float32>(i)}));
    records.push_back(MakeRecord(MakeHandle(81), {8.0f, 8.0f, 6.0f}, {4600.0f, 0.5f, 4600.0f}));
    tlas.SyncFromRecords(records);

    Mathematics::Ray3D ray;
    ray.origin = {8.0f, 8.0f, 0.0f};
    ray.direction = {0.0f, 0.0f, 1.0f};
    ECS::EntityHandle ignore[] = {MakeHandle(2), MakeHandle(81)};
    TraverseRayOptions opts;
    opts.IgnoreEntities = ignore;
    ExpectOrderedSectorHits(tlas, ray, opts);
    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    ExpectOrderedSectorHits(tlas, ray, opts);
    EXPECT_EQ(allocations.Count(), 0u);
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

// Every renderable of the world, sorted by id.
std::vector<ECS::EntityHandle> RenderablesOf(ECS::World& world)
{
    std::vector<ECS::EntityHandle> ids;
    for (const RenderExtractionSystem::WorldRenderableRecord& record : GatherRecords(world))
        ids.push_back(record.entity);
    std::sort(ids.begin(), ids.end());
    return ids;
}

// Removes T from `e`, or adds a default T when `e` has none.
template <typename T>
void ToggleComponent(ECS::World& world, ECS::EntityHandle e)
{
    if (world.HasComponent<T>(e))
        world.RemoveComponentImmediate<T>(e);
    else
        world.AddComponentImmediate<T>(e, T{});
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

TEST_F(SceneTlasRequestFixture, RepeatedWaitsScanForMoversOnlyAfterAWrite)
{
    ECS::World world;
    auto e = MakeRealEntity(world, {5.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.WaitCurrent(world);
    MoveEntity(world, e, {8.0f, 0.0f, 0.0f});
    tlas.WaitCurrent(world);
    EXPECT_EQ(SceneTlasTestAccess::RefitScanCount(tlas), 1u);
    ASSERT_EQ(CubeHitCount(tlas, {8.0f, 0.0f, 0.0f}, 0.25f, e), 1);

    // The same freshness check runs before every scene ray, even in one batch.
    constexpr int kRequests = 256;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        for (int i = 0; i < kRequests; ++i)
            tlas.WaitCurrent(world);
        EXPECT_EQ(allocations.Count(), 0u);
    }
    EXPECT_EQ(SceneTlasTestAccess::RefitScanCount(tlas), 1u);

    MoveEntity(world, e, {12.0f, 0.0f, 0.0f});
    tlas.WaitCurrent(world);
    EXPECT_EQ(SceneTlasTestAccess::RefitScanCount(tlas), 2u);
    EXPECT_EQ(CubeHitCount(tlas, {8.0f, 0.0f, 0.0f}, 0.25f, e), 0);
    EXPECT_EQ(CubeHitCount(tlas, {12.0f, 0.0f, 0.0f}, 0.25f, e), 1);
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

// The cube of 1 m around `center` that a reader of one place asks for.
bool HasChangedAt(const SceneTlas& tlas, const Mathematics::Vector3& center, uint64 version)
{
    constexpr float32 kHalfSize = 0.5f;
    const Mathematics::Vector3 half(kHalfSize, kHalfSize, kHalfSize);
    return tlas.HasChangedIn(Mathematics::WorldPosition{}, Mathematics::AABB{center - half, center + half}, version);
}

// A move changes the place that the mesh left and the one that it took, and a new model the place of its mesh. Every
// other place stays as it was.
TEST_F(SceneTlasRequestFixture, AChangeIsToldOnlyWhereItIs)
{
    const Mathematics::Vector3 rest{5.0f, 0.0f, 0.0f};
    const Mathematics::Vector3 from{100.0f, 0.0f, 0.0f};
    const Mathematics::Vector3 to{120.0f, 0.0f, 0.0f};
    ECS::World world;
    const auto still = MakeRealEntity(world, rest);
    const auto mover = MakeRealEntity(world, from);
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 before = tlas.Version();
    EXPECT_FALSE(HasChangedAt(tlas, from, before)) << "nothing changed since the last read";

    MoveEntity(world, mover, to);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_TRUE(HasChangedAt(tlas, from, before)) << "the place that the mesh left";
    EXPECT_TRUE(HasChangedAt(tlas, to, before)) << "the place that the mesh took";
    EXPECT_FALSE(HasChangedAt(tlas, rest, before)) << "a mesh moved elsewhere";
    EXPECT_FALSE(HasChangedAt(tlas, (from + to) * 0.5f, before)) << "the mesh never was between the two places";

    const uint64 moved = tlas.Version();
    const Rendering::RenderLayerMask layers = world.GetComponent<Components::MeshRenderer>(still)->RenderLayers;
    world.GetComponentForWrite<Components::MeshRenderer>(still)->modelAssetGuid =
        Components::ModelRef(GUID::Derive(GUID::Null(), "another model"));
    ASSERT_EQ(world.GetComponent<Components::MeshRenderer>(still)->RenderLayers, layers);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_TRUE(HasChangedAt(tlas, rest, moved)) << "the mesh took another model";
    EXPECT_FALSE(HasChangedAt(tlas, to, moved));
}

// A mesh that arrives, and one that leaves, changes the place where it stands and no other, also one that is too large
// for the sectors of the tree.
TEST_F(SceneTlasRequestFixture, AMeshThatArrivesOrLeavesIsToldWhereItIs)
{
    const Mathematics::Vector3 rest{5.0f, 0.0f, 0.0f};
    const Mathematics::Vector3 place{100.0f, -20.0f, 0.0f};
    for (const float32 halfSize : {0.5f, 4600.0f})
    {
        SCOPED_TRACE(halfSize);
        ECS::World world;
        MakeRealEntity(world, rest);
        SceneTlas& tlas = GetSceneTlas(world);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        const uint64 before = tlas.Version();

        const auto mesh = MakeRealEntity(world, place, {halfSize, 0.5f, halfSize});
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        EXPECT_TRUE(HasChangedAt(tlas, place, before)) << "the mesh arrived";
        EXPECT_FALSE(HasChangedAt(tlas, rest, before));

        const uint64 arrived = tlas.Version();
        world.DestroyEntityImmediate(mesh);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        EXPECT_TRUE(HasChangedAt(tlas, place, arrived)) << "the mesh left";
        EXPECT_FALSE(HasChangedAt(tlas, rest, arrived));
    }
}

// The tree holds a bounded number of changes. A reader that comes back after more of them, one that read another tree,
// and one that read the tree before it was cleared cannot know what is new: every place can have changed.
TEST_F(SceneTlasRequestFixture, AReaderThatMissedChangesIsToldThatEveryPlaceCanHaveChanged)
{
    constexpr int kMoreMovesThanTheTreeHolds = 600; // each one leaves a place and takes one
    const Mathematics::Vector3 rest{5.0f, 0.0f, 0.0f};
    ECS::World world;
    MakeRealEntity(world, rest);
    const auto mover = MakeRealEntity(world, {100.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 longAgo = tlas.Version();
    uint64 lastFrame = longAgo;
    for (int move = 0; move < kMoreMovesThanTheTreeHolds; ++move)
    {
        lastFrame = tlas.Version();
        MoveEntity(world, mover, {100.0f + 0.1f * static_cast<float32>(move + 1), 0.0f, 0.0f});
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        ASSERT_FALSE(HasChangedAt(tlas, rest, lastFrame)) << "a reader of every frame, move " << move;
    }
    EXPECT_TRUE(HasChangedAt(tlas, rest, longAgo));

    SceneTlas other;
    other.SyncFromRecords(GatherRecords(world));
    EXPECT_TRUE(HasChangedAt(other, rest, tlas.Version())) << "a version of an older tree";
    EXPECT_TRUE(HasChangedAt(tlas, rest, other.Version())) << "a version of a newer tree";

    const uint64 beforeTheClear = tlas.Version();
    tlas.Clear();
    EXPECT_TRUE(HasChangedAt(tlas, rest, beforeTheClear));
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

// A request that refits moved leaves after the first refits takes no heap memory: every scratch
// that the refit uses keeps its capacity.
TEST_F(SceneTlasRequestFixture, AWarmRefitAllocatesNothing)
{
    constexpr int kMovers = 64;
    constexpr int kWarmFrames = 2;
    ECS::World world;
    std::vector<ECS::EntityHandle> movers;
    for (int i = 0; i < kMovers; ++i)
        movers.push_back(MakeRealEntity(world, {2.0f * static_cast<float32>(i), 0.0f, 0.0f}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const auto moveAll = [&world, &movers](int frame)
    {
        for (int i = 0; i < kMovers; ++i)
            MoveEntity(world, movers[i], {2.0f * static_cast<float32>(i), static_cast<float32>(frame), 0.0f});
    };
    for (int frame = 1; frame <= kWarmFrames; ++frame)
    {
        moveAll(frame);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    }

    moveAll(kWarmFrames + 1);
    const uint64 refitsBefore = tlas.GetRefitLeafCountForTesting();
    const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_EQ(tlas.GetRefitLeafCountForTesting(), refitsBefore + kMovers) << "the request did not refit the movers";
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

// An entity with no renderer that comes and goes changes no leaf: the request gathers no record and takes
// no heap memory, however many renderables the scene holds.
TEST_F(SceneTlasRequestFixture, AnEntityWithNoRendererThatComesAndGoesGathersNoRecord)
{
    constexpr int kRenderables = 100'000;
    constexpr int kSide = 316;
    constexpr int kCycles = 3; // the first cycle makes the archetype and the query's scratch
    ECS::World world;
    for (int i = 0; i < kRenderables; ++i)
        MakeRealEntity(world, {10.0f + static_cast<float32>(i % kSide), 0.0f, 10.0f + static_cast<float32>(i / kSide)});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 gatheredBefore = tlas.GetGatheredRecordCountForTesting();
    ASSERT_EQ(gatheredBefore, static_cast<uint64>(kRenderables));
    const uint64 versionBefore = tlas.Version();

    for (int cycle = 0; cycle < kCycles; ++cycle)
    {
        const ECS::EntityHandle spawned = world.CreateEntity();
        world.AddComponentImmediate<Components::WorldTransform>(spawned, Components::WorldTransform{});
        {
            const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
            EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
            EXPECT_TRUE(cycle == 0 || allocations.Count() == 0u) << "cycle " << cycle;
        }
        world.DestroyEntityImmediate(spawned);
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    }
    EXPECT_EQ(tlas.GetGatheredRecordCountForTesting() - gatheredBefore, 0u);
    EXPECT_EQ(tlas.Version(), versionBefore) << "the tree is the same, so its version must be";
}

// A spawn and a despawn between two requests leave the number of renderables equal. The refit job meets the
// new row, in the serial loop and in the last chunk of a fork, and the tree is ready only after the reconcile.
TEST_F(SceneTlasRequestFixture, ASpawnAndADespawnTogetherAreReconciledBeforeReady)
{
    constexpr int kRenderables = 64;
    for (const uint32 refitChunks : {1u, 4u})
    {
        JobSystem::WorkStealingThreadPool pool(2);
        ECS::World world;
        world.SetJobSystem(&pool);
        std::vector<ECS::EntityHandle> entities;
        for (int i = 0; i < kRenderables; ++i)
            entities.push_back(MakeRealEntity(world, {2.0f * static_cast<float32>(i), 0.0f, 0.0f}));
        SceneTlas tlas;
        tlas.SetParallelRefitChunkCountForTesting(refitChunks);
        tlas.WaitCurrent(world);

        world.DestroyEntityImmediate(entities.front());
        const ECS::EntityHandle spawned = MakeRealEntity(world, {-20.0f, 0.0f, 0.0f}); // the last row of its chunk
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating);
        do
            WaitUntilNoWorkInFlight(tlas);
        while (tlas.CheckRequest(world) != SceneTlas::Readiness::Ready);

        EXPECT_EQ(tlas.GetReconcileCountForTesting(), 2u) << refitChunks << " chunk(s)";
        EXPECT_EQ(CubeHitCount(tlas, {-20.0f, 0.0f, 0.0f}, 1.0f, spawned), 1) << refitChunks << " chunk(s)";
        EXPECT_FALSE(tlas.Contains(entities.front())) << refitChunks << " chunk(s)";
    }
}

// A tree that nobody requested holds nothing. A check of it makes the first request, and does not call the empty tree
// an answer.
TEST_F(SceneTlasRequestFixture, ACheckWithNoRequestBeforeItMakesTheFirstOne)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    const ECS::EntityHandle entity = MakeRealEntity(world, {0.0f, 0.0f, 0.0f});
    SceneTlas tlas;
    {
        WorkerBlocker blocker(pool);
        EXPECT_EQ(tlas.CheckRequest(world), SceneTlas::Readiness::Updating);
        EXPECT_EQ(tlas.CheckRequest(world), SceneTlas::Readiness::Updating);
    }
    WaitUntilNoWorkInFlight(tlas);
    ASSERT_EQ(tlas.CheckRequest(world), SceneTlas::Readiness::Ready);
    EXPECT_TRUE(tlas.Contains(entity));
}

// Several readers in one frame, while a renderable moves in every frame: each finds the tree ready in at least every
// second frame, and the tree follows the move. No reader takes the work over.
TEST_F(SceneTlasRequestFixture, EachReaderOfAMovingSceneFindsTheTreeReady)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    const ECS::EntityHandle moving = MakeRealEntity(world, {0.0f, 0.0f, 0.0f});
    const SceneTlas& tlas = GetSceneTlas(world);
    std::array<SceneTlasReader, 4> readers;
    std::array<int, 4> found{};
    constexpr int kFrames = 40;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        auto* transform = world.GetComponentForWrite<Components::WorldTransform>(moving);
        transform->Position.X += 1.0;
        ++transform->Version;
        {
            // Within a frame no work ends.
            WorkerBlocker blocker(pool);
            for (std::size_t reader = 0; reader < readers.size(); ++reader)
            {
                found[reader] += readers[reader].Ready(world) != nullptr ? 1 : 0;
                readers[reader].RequestNext(world);
            }
        }
        WaitUntilNoWorkInFlight(tlas);
    }
    for (std::size_t reader = 0; reader < readers.size(); ++reader)
        EXPECT_GE(found[reader], kFrames / 2 - 1) << "reader " << reader;
    ASSERT_NE(readers[0].Ready(world), nullptr);
    EXPECT_EQ(CubeHitCount(tlas, {static_cast<float32>(kFrames), 0.0f, 0.0f}, 4.0f, moving), 1);
}

// A reader that missed the tree and never comes back (its view closed) does not stop the others from newer trees.
TEST_F(SceneTlasRequestFixture, AReaderThatIsGoneDoesNotHoldTheTree)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    const ECS::EntityHandle moving = MakeRealEntity(world, {0.0f, 0.0f, 0.0f});
    const SceneTlas& tlas = GetSceneTlas(world);
    SceneTlasReader reader;
    {
        WorkerBlocker blocker(pool);
        EXPECT_EQ(reader.Ready(world), nullptr);
        SceneTlasReader gone;
        EXPECT_EQ(gone.Ready(world), nullptr);
    }
    WaitUntilNoWorkInFlight(tlas);
    for (int frame = 0; frame < 3; ++frame)
    {
        auto* transform = world.GetComponentForWrite<Components::WorldTransform>(moving);
        transform->Position.X = 100.0;
        ++transform->Version;
        ASSERT_NE(reader.Ready(world), nullptr);
        reader.RequestNext(world);
        WaitUntilNoWorkInFlight(tlas);
    }
    EXPECT_EQ(CubeHitCount(tlas, {100.0f, 0.0f, 0.0f}, 1.0f, moving), 1) << "the readers still read the first tree";
}

// The snapshot version tells whether a ready tree holds a write.
TEST_F(SceneTlasRequestFixture, TheSnapshotVersionTellsWhichWritesTheTreeHolds)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    MakeRealEntity(world, {0.0f, 0.0f, 0.0f});
    SceneTlas tlas;
    tlas.WaitCurrent(world);
    EXPECT_GE(tlas.SnapshotVersion(), world.GetGlobalSystemVersion());

    const ECS::EntityHandle spawned = MakeRealEntity(world, {50.0f, 0.0f, 0.0f});
    const uint64 afterTheSpawn = world.GetGlobalSystemVersion();
    ASSERT_EQ(tlas.CheckRequest(world), SceneTlas::Readiness::Ready) << "nobody asked for a tree of the spawn";
    EXPECT_LT(tlas.SnapshotVersion(), afterTheSpawn);
    tlas.WaitCurrent(world);
    EXPECT_GE(tlas.SnapshotVersion(), afterTheSpawn);
    EXPECT_TRUE(tlas.Contains(spawned));
}

// A reader that stopped reads no tree that nobody kept current: its next call asks for a new one.
TEST_F(SceneTlasRequestFixture, AReaderThatStoppedAsksForANewTree)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    MakeRealEntity(world, {0.0f, 0.0f, 0.0f});
    const SceneTlas& tlas = GetSceneTlas(world);
    SceneTlasReader reader;
    EXPECT_EQ(reader.Ready(world), nullptr) << "nobody requested the tree yet";
    WaitUntilNoWorkInFlight(tlas);
    ASSERT_NE(reader.Ready(world), nullptr);
    reader.Stop();

    const ECS::EntityHandle spawned = MakeRealEntity(world, {50.0f, 0.0f, 0.0f});
    EXPECT_EQ(reader.Ready(world), nullptr) << "the tree is older than the pause of the reader";
    WaitUntilNoWorkInFlight(tlas);
    ASSERT_NE(reader.Ready(world), nullptr);
    EXPECT_TRUE(tlas.Contains(spawned));
}

// Random structural edits: a spawn, a despawn, a renderer or a LocalBounds that is added or removed, the
// Disabled tag, and an entity with no renderer. After each frame the answers equal a reference that reads
// every renderable, and the tree has reconciled once for each frame that changed the set of renderables.
TEST_F(SceneTlasRequestFixture, StructuralEditsReconcileOnlyWhenTheSetOfRenderablesChanged)
{
    constexpr int kEntities = 100;
    constexpr int kFrames = 300;
    constexpr int kEditsPerFrame = 2;
    enum Edit : int { Spawn, Despawn, Renderer, Bounds, Disable, SpawnWithNoRenderer, Move, EditCount };
    const Mathematics::Vector3 halfExtents{2.0f, 2.0f, 2.0f}; // not the box of a renderable with no LocalBounds
    std::mt19937 rng(9318u);
    std::uniform_real_distribution<float32> coord(10.0f, 90.0f);
    std::uniform_int_distribution<int> pickEdit(0, EditCount - 1);
    ECS::World world;
    std::vector<ECS::EntityHandle> entities;
    for (int i = 0; i < kEntities; ++i)
        entities.push_back(MakeRealEntity(world, {coord(rng), 0.0f, coord(rng)}, halfExtents));
    SceneTlas& tlas = GetSceneTlas(world);
    SceneTlas reference;
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    std::vector<ECS::EntityHandle> before = RenderablesOf(world);
    uint64 expectedReconciles = 1u;
    int equalCountSwaps = 0;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        for (int edit = 0; edit < kEditsPerFrame; ++edit)
        {
            const std::size_t index = std::uniform_int_distribution<std::size_t>(0, entities.size() - 1)(rng);
            const ECS::EntityHandle e = entities[index];
            switch (pickEdit(rng))
            {
            case Spawn:
                entities.push_back(MakeRealEntity(world, {coord(rng), 0.0f, coord(rng)}, halfExtents));
                break;
            case Despawn:
                world.DestroyEntityImmediate(e);
                entities.erase(entities.begin() + static_cast<std::ptrdiff_t>(index));
                break;
            case Renderer: ToggleComponent<Components::MeshRenderer>(world, e); break;
            case Bounds: ToggleComponent<Components::LocalBounds>(world, e); break;
            case Disable: ToggleComponent<ECS::Disabled>(world, e); break;
            case SpawnWithNoRenderer: ToggleComponent<Components::WorldTransform>(world, world.CreateEntity()); break;
            case Move: MoveEntity(world, e, {coord(rng), 0.0f, coord(rng)}); break;
            }
        }
        std::vector<ECS::EntityHandle> now = RenderablesOf(world);
        if (now != before)
        {
            ++expectedReconciles;
            equalCountSwaps += now.size() == before.size() ? 1 : 0;
        }
        before = std::move(now);

        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        reference.SyncFromRecords(GatherRecords(world));
        ASSERT_EQ(tlas.GetReconcileCountForTesting(), expectedReconciles) << "frame " << frame;
        ASSERT_EQ(tlas.InstanceCount(), reference.InstanceCount()) << "frame " << frame;
        for (float32 x = 0.0f; x <= 100.0f; x += 20.0f)
            for (float32 z = 0.0f; z <= 100.0f; z += 20.0f)
                ASSERT_EQ(EntitiesNear(tlas, {x, 0.0f, z}, 10.0f), EntitiesNear(reference, {x, 0.0f, z}, 10.0f))
                    << "frame " << frame << " probe (" << x << ", " << z << ")";
    }
    EXPECT_GT(equalCountSwaps, 0) << "no frame swapped a renderable for another, so the check proves less";
    EXPECT_LT(expectedReconciles, static_cast<uint64>(kFrames));
}

// A refit that moves an entity into a sector it has no replica in moves its
// leaves before the tree reports Ready, with no reconcile: no stale replica,
// found at the new position only.
TEST_F(SceneTlasRequestFixture, SectorCrossingIsPatchedBeforeReady)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {-300.0f, 0.0f, 0.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    MoveEntity(world, e, {1024.0f, 0.0f, 0.0f}); // sector (1,0,0)
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    EXPECT_EQ(tlas.InstanceCount(), 1u);
    EXPECT_EQ(CubeHitCount(tlas, {1024.0f, 0.0f, 0.0f}, 2.0f, e), 1);
    EXPECT_EQ(CubeHitCount(tlas, {-300.0f, 0.0f, 0.0f}, 2.0f, e), 0);
}

// A refit that moves a box 1.6 m into a sector that it did not overlap, under the hysteresis, is
// patched before Ready: the new sector gets its leaf, and the old one keeps its leaf.
TEST_F(SceneTlasRequestFixture, AShortCrossingUnderTheHysteresisIsPatchedBeforeReady)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {1534.0f, 10.0f, 10.0f}, {1.0f, 0.5f, 0.5f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(tlas.GetLeafCountForTesting(), 1u);

    MoveEntity(world, e, {1535.6f, 10.0f, 10.0f});
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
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
// takes an entity into a sector it has no replica in is patched before
// Ready, and a cube that touches only that sector finds it.
TEST_F(SceneTlasRequestFixture, AShortMoveIntoASectorWithNoReplicaIsPatchedBeforeReady)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {1537.0f, 10.0f, 10.0f}); // sector (2,0,0)
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    MoveEntity(world, e, {1535.0f, 10.0f, 10.0f}); // sector (1,0,0), 2 m away: the band is 102.4 m
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    EXPECT_EQ(CubeHitCount(tlas, {1535.0f, 10.0f, 10.0f}, 0.6f, e), 1);
}

// A replica set that grows inside the band stays in (Z, Y, X) order: a later
// box over the same two sectors, out of the band, matches it and is refit
// without routing.
TEST_F(SceneTlasRequestFixture, AReplicaSetThatGrewInsideTheBandMatchesTheSameSectorsLater)
{
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    auto e = MakeRealEntity(world, {511.0f, 10.0f, 10.0f}, {0.1f, 0.1f, 0.1f}); // sector (0,0,0)
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    MoveEntity(world, e, {513.0f, 10.0f, 10.0f}); // into (1,0,0), inside the band
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 routedAfterGrowth = tlas.GetRoutedRecordCountForTesting();

    MoveEntity(world, e, {512.0f, 120.0f, 10.0f}); // over x = 512, 110 m up: out of the band
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting(), routedAfterGrowth);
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
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u) << "a bounds write reconciled every record";
}

namespace
{

// True when a ray straight down onto `point` from 50 m above it, on the render layers `layers`, visits `e`.
bool DownRayHits(const SceneTlas& tlas, const Mathematics::Vector3& point, ECS::EntityHandle e,
                 Rendering::RenderLayerMask layers = Rendering::RenderLayerMask::All())
{
    const Mathematics::WorldRay ray{Mathematics::WorldPosition::FromVector3({point.x, point.y + 50.0f, point.z}),
                                    {0.0f, -1.0f, 0.0f}};
    TraverseRayOptions options;
    options.LayerMask = layers;
    bool hit = false;
    tlas.TraverseRay(ray, options, [&hit, e](const TlasInstance& inst, float32, float32)
    {
        hit = hit || inst.Entity == e;
        return true;
    });
    return hit;
}

// One hit of a ray: the entity, its entry and exit distances, and the render layers of its leaf.
struct RayHit
{
    ECS::EntityHandle Entity{};
    float32           TEnter = 0.0f;
    float32           TExit = 0.0f;
    uint32            Layers = 0u;

    bool operator==(const RayHit& other) const
    {
        return Entity == other.Entity && TEnter == other.TEnter && TExit == other.TExit && Layers == other.Layers;
    }
};

// Every hit of `ray` in visit order. Hits that enter at the same distance are sorted by entity, since
// the traversal orders only by entry.
std::vector<RayHit> HitsOf(const SceneTlas& tlas, const Mathematics::WorldRay& ray)
{
    std::vector<RayHit> hits;
    tlas.TraverseRay(ray, {}, [&hits](const TlasInstance& inst, float32 tEnter, float32 tExit)
    {
        hits.push_back({inst.Entity, tEnter, tExit, inst.LayerMask.Bits});
        return true;
    });
    std::stable_sort(hits.begin(), hits.end(), [](const RayHit& a, const RayHit& b)
                     { return a.TEnter < b.TEnter || (a.TEnter == b.TEnter && a.Entity < b.Entity); });
    return hits;
}

// A fixed set of rays over the square [352, 672] on x and z, around the sector corner at (512, 512):
// rays straight down on a grid, and level rays across the corner along x, z and both diagonals.
std::vector<Mathematics::WorldRay> CornerRays()
{
    std::vector<Mathematics::WorldRay> rays;
    for (float32 x = 352.0f; x <= 672.0f; x += 40.0f)
        for (float32 z = 352.0f; z <= 672.0f; z += 40.0f)
            rays.push_back({Mathematics::WorldPosition::FromVector3({x, 50.0f, z}), {0.0f, -1.0f, 0.0f}});
    for (float32 offset = 352.0f; offset <= 672.0f; offset += 80.0f)
    {
        rays.push_back({Mathematics::WorldPosition::FromVector3({300.0f, 0.0f, offset}), {1.0f, 0.0f, 0.0f}});
        rays.push_back({Mathematics::WorldPosition::FromVector3({offset, 0.0f, 300.0f}), {0.0f, 0.0f, 1.0f}});
    }
    rays.push_back({Mathematics::WorldPosition::FromVector3({300.0f, 0.0f, 300.0f}), {0.70710678f, 0.0f, 0.70710678f}});
    rays.push_back({Mathematics::WorldPosition::FromVector3({724.0f, 0.0f, 300.0f}), {-0.70710678f, 0.0f, 0.70710678f}});
    return rays;
}

// The position of a live entity's WorldTransform, relative to the world origin.
Mathematics::Vector3 PositionOf(ECS::World& world, ECS::EntityHandle e)
{
    return world.GetComponent<Components::WorldTransform>(e)->GetPosition() - Mathematics::WorldPosition{};
}

} // namespace

// A train of 6 cars of 10 rows each that crosses the sector corner at (512, 512) among many still
// renderables routes the rows that crossed only, and no reconcile runs or gathers records. A ray finds
// each car on the far side of the corner and no longer on the near side.
TEST_F(SceneTlasRequestFixture, ATrainThatCrossesASectorCornerRoutesOnlyTheRowsThatCrossed)
{
    constexpr int kStill = 256;
    constexpr int kCars = 6;
    constexpr int kRowsPerCar = 10;
    constexpr uint64 kRowsThatCrossed = kCars * kRowsPerCar;
    ECS::World world;
    for (int i = 0; i < kStill; ++i)
        MakeRealEntity(world, {300.0f + 2.0f * static_cast<float32>(i % 64), 0.0f, 300.0f + 2.0f * static_cast<float32>(i / 64)});
    const auto carRow = [](int car, int row, float32 corner)
    {
        return Mathematics::Vector3{corner + 3.0f * static_cast<float32>(row), 0.0f, corner + 12.0f * static_cast<float32>(car)};
    };
    std::vector<ECS::EntityHandle> train;
    for (int car = 0; car < kCars; ++car)
        for (int row = 0; row < kRowsPerCar; ++row)
            train.push_back(MakeRealEntity(world, carRow(car, row, 380.0f))); // sector (0,0,0)
    const auto slowMover = MakeRealEntity(world, {100.0f, 0.0f, 100.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 routedBefore = tlas.GetRoutedRecordCountForTesting();
    const uint64 gatheredBefore = tlas.GetGatheredRecordCountForTesting();

    for (int car = 0; car < kCars; ++car)
        for (int row = 0; row < kRowsPerCar; ++row)
            MoveEntity(world, train[static_cast<std::size_t>(car * kRowsPerCar + row)], carRow(car, row, 640.0f)); // sector (1,0,1)
    MoveEntity(world, slowMover, {101.0f, 0.0f, 100.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, kRowsThatCrossed);
    EXPECT_EQ(tlas.GetGatheredRecordCountForTesting(), gatheredBefore);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    for (int car = 0; car < kCars; ++car)
    {
        const ECS::EntityHandle first = train[static_cast<std::size_t>(car * kRowsPerCar)];
        EXPECT_TRUE(DownRayHits(tlas, carRow(car, 0, 640.0f), first)) << "car " << car;
        EXPECT_FALSE(DownRayHits(tlas, carRow(car, 0, 380.0f), first)) << "car " << car;
    }
    EXPECT_TRUE(DownRayHits(tlas, {101.0f, 0.0f, 100.0f}, slowMover));
    EXPECT_EQ(tlas.GetLeafCountForTesting(), static_cast<uint64>(kStill + kRowsThatCrossed + 1));
}

// A row moved 1,000 m away and back (a way to hide it) routes its own record at each move, and no
// reconcile runs.
TEST_F(SceneTlasRequestFixture, ARowMovedFarAndBackRoutesOnlyItsOwnRecord)
{
    constexpr int kStill = 64;
    ECS::World world;
    for (int i = 0; i < kStill; ++i)
        MakeRealEntity(world, {2.0f * static_cast<float32>(i), 0.0f, 0.0f});
    const auto row = MakeRealEntity(world, {10.0f, 0.0f, 30.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    const uint64 routedBefore = tlas.GetRoutedRecordCountForTesting();
    const uint64 gatheredBefore = tlas.GetGatheredRecordCountForTesting();
    MoveEntity(world, row, {1010.0f, 0.0f, 30.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, 1u);
    EXPECT_FALSE(DownRayHits(tlas, {10.0f, 0.0f, 30.0f}, row));

    MoveEntity(world, row, {10.0f, 0.0f, 30.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, 2u);
    EXPECT_TRUE(DownRayHits(tlas, {10.0f, 0.0f, 30.0f}, row));
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    EXPECT_EQ(tlas.GetGatheredRecordCountForTesting(), gatheredBefore);
}

// A MeshRenderer.RenderLayers write is honored by the next ray that filters on render layers: the
// write routes the row's own record, and no reconcile runs or gathers records. A write of the same
// layers routes nothing.
TEST_F(SceneTlasRequestFixture, ALayerWriteIsHonoredByTheNextRayWithNoReconcile)
{
    constexpr int kStill = 64;
    const Mathematics::Vector3 at{10.0f, 0.0f, 30.0f};
    ECS::World world;
    for (int i = 0; i < kStill; ++i)
        MakeRealEntity(world, {2.0f * static_cast<float32>(i), 0.0f, 0.0f});
    const auto row = MakeRealEntity(world, at);
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_TRUE(DownRayHits(tlas, at, row, Rendering::RenderLayerMask::FromLayer(0)));
    const uint64 routedBefore = tlas.GetRoutedRecordCountForTesting();
    const uint64 gatheredBefore = tlas.GetGatheredRecordCountForTesting();

    world.GetComponentForWrite<Components::MeshRenderer>(row)->RenderLayers = Rendering::RenderLayerMask::FromLayer(3);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_TRUE(DownRayHits(tlas, at, row, Rendering::RenderLayerMask::FromLayer(3)));
    EXPECT_FALSE(DownRayHits(tlas, at, row, Rendering::RenderLayerMask::FromLayer(0)));
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, 1u);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    EXPECT_EQ(tlas.GetGatheredRecordCountForTesting(), gatheredBefore);

    world.GetComponentForWrite<Components::MeshRenderer>(row)->RenderLayers = Rendering::RenderLayerMask::FromLayer(3);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, 1u) << "a write of the same layers routed the row";
}

// Each ray of a fixed set gets the same hits (entities, order, distances, layers) from a tree asked every frame as from
// one reconciled every frame, through sector crossings, writes of layers and bounds, oversize changes, far moves, spawns,
// despawns, disables and a scene load. HasChangedIn tells each column whose hits change in a frame.
TEST_F(SceneTlasRequestFixture, PatchedAnswersMatchAReferenceReconciledEveryFrame)
{
    constexpr int kEntities = 160;
    constexpr int kFrames = 40;
    constexpr int kFarRows = 10;
    const Mathematics::Vector3 kOversizeHalfExtents{4600.0f, 0.5f, 4600.0f};
    std::mt19937 rng(1218u);
    std::uniform_real_distribution<float32> coord(392.0f, 632.0f);
    std::uniform_int_distribution<int> pick(0, kEntities - 1);
    std::uniform_real_distribution<float32> jump(-60.0f, 60.0f);
    std::uniform_int_distribution<uint32> layer(0u, 3u);
    ECS::World world;
    std::vector<ECS::EntityHandle> entities;
    const auto spawnField = [&]
    {
        for (int i = 0; i < kEntities; ++i)
            entities.push_back(MakeRealEntity(world, {coord(rng), 0.0f, coord(rng)}));
    };
    spawnField();
    const auto oversize = MakeRealEntity(world, {512.0f, -20.0f, 512.0f}, kOversizeHalfExtents);
    SceneTlas& onDemand = GetSceneTlas(world);
    SceneTlas reference;
    const std::vector<Mathematics::WorldRay> rays = CornerRays();
    std::vector<std::vector<RayHit>> hitsBefore(rays.size());
    uint64 versionBefore = 0u;
    int quietColumns = 0;
    const auto setHalfExtents = [&world](ECS::EntityHandle e, const Mathematics::Vector3& halfExtents)
    { world.GetComponentForWrite<Components::LocalBounds>(e)->Box.halfExtents = halfExtents; };
    const auto setLayer = [&world](ECS::EntityHandle e, uint32 layerIndex)
    { world.GetComponentForWrite<Components::MeshRenderer>(e)->RenderLayers = Rendering::RenderLayerMask::FromLayer(layerIndex); };

    for (int frame = 0; frame < kFrames; ++frame)
    {
        for (int m = 0; m < kEntities / 4; ++m)
        {
            const ECS::EntityHandle e = entities[static_cast<std::size_t>(pick(rng))];
            if (!world.IsValid(e) || world.HasComponent<ECS::Disabled>(e))
                continue;
            const Mathematics::Vector3 at = PositionOf(world, e);
            MoveEntity(world, e, {at.x + jump(rng), 0.0f, at.z + jump(rng)});
        }
        for (int w = 0; w < kEntities / 16; ++w)
        {
            const ECS::EntityHandle e = entities[static_cast<std::size_t>(pick(rng))];
            if (world.IsValid(e) && !world.HasComponent<ECS::Disabled>(e))
                setLayer(e, layer(rng));
        }
        if (frame == 2 || frame == 20)
            setLayer(oversize, layer(rng) + 4u);
        if (frame == 4)
            setHalfExtents(oversize, {3.0f, 0.5f, 3.0f});
        if (frame == 6 && world.IsValid(entities[2]))
            setHalfExtents(entities[2], {80.0f, 1.0f, 80.0f});
        if (frame == 8)
            setHalfExtents(oversize, kOversizeHalfExtents);
        if (frame == 10)
        {
            world.DestroyEntityImmediate(entities.front());
            entities.push_back(MakeRealEntity(world, {coord(rng), 0.0f, coord(rng)}));
        }
        if (frame == 12 || frame == 13)
        {
            const float32 shift = frame == 12 ? 1000.0f : -1000.0f;
            for (int i = 0; i < kFarRows; ++i)
            {
                const ECS::EntityHandle e = entities[static_cast<std::size_t>(10 + i)];
                const Mathematics::Vector3 at = PositionOf(world, e);
                MoveEntity(world, e, {at.x + shift, 0.0f, at.z});
            }
        }
        if (frame == 14)
            world.SetEntityEnabledImmediate(entities[1], false);
        if (frame == 18)
            world.SetEntityEnabledImmediate(entities[1], true);
        if (frame == 26)
        {
            for (const ECS::EntityHandle e : entities)
                if (world.IsValid(e))
                    world.DestroyEntityImmediate(e);
            entities.clear();
            spawnField();
        }
        reference.SyncFromRecords(GatherRecords(world));
        ASSERT_EQ(onDemand.RequestCurrent(world), SceneTlas::Readiness::Ready);
        ASSERT_EQ(onDemand.GetLeafCountForTesting(), reference.GetLeafCountForTesting()) << "frame " << frame;
        for (std::size_t r = 0; r < rays.size(); ++r)
        {
            const std::vector<RayHit> hits = HitsOf(onDemand, rays[r]);
            ASSERT_EQ(hits, HitsOf(reference, rays[r])) << "frame " << frame << " ray " << r;
            if (rays[r].Direction.y == -1.0f)
            {
                constexpr float32 kDepth = 100.0f;
                const bool told = onDemand.HasChangedIn(
                    rays[r].Origin, Mathematics::AABB{{0.0f, -kDepth, 0.0f}, {0.0f, 0.0f, 0.0f}}, versionBefore);
                ASSERT_TRUE(told || hits == hitsBefore[r]) << "a change was not told, frame " << frame << " ray " << r;
                quietColumns += told ? 0 : 1;
            }
            hitsBefore[r] = hits;
        }
        versionBefore = onDemand.Version();
    }
    EXPECT_GT(quietColumns, 0) << "every column was told as changed in every frame: the check proves nothing";
    EXPECT_EQ(onDemand.GetReconcileCountForTesting(), 5u)
        << "only the first request and the four structural frames reconcile";
}

// Movers routed one by one onto the same spot of a sector with 2,000 still rows stack up in its tree.
// The edit bound of that sector allows more inserts than the traversal's depth, so the depth guard
// keeps the tree traversable, and a ray at the spot finds every mover.
TEST_F(SceneTlasRequestFixture, ManyMoversRoutedOntoOneSpotStayTraversable)
{
    constexpr int kStillColumns = 50;
    constexpr int kStill = 2000;
    constexpr int kMovers = 300;
    ECS::World world;
    for (int i = 0; i < kStill; ++i) // sector (2,0,0), on a 16 m grid
        MakeRealEntity(world, {1650.0f + 16.0f * static_cast<float32>(i % kStillColumns), 0.0f,
                               -320.0f + 16.0f * static_cast<float32>(i / kStillColumns)});
    std::vector<ECS::EntityHandle> movers;
    for (int i = 0; i < kMovers; ++i)
        movers.push_back(MakeRealEntity(world, {2.0f * static_cast<float32>(i % 100), 0.0f, 2.0f * static_cast<float32>(i / 100)}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    const Mathematics::Vector3 spot{2048.0f, 0.0f, 0.0f}; // between the still rows of sector (2,0,0)
    for (const ECS::EntityHandle e : movers)
    {
        MoveEntity(world, e, spot);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    }
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    std::size_t found = 0;
    for (const ECS::EntityHandle e : movers)
        found += DownRayHits(tlas, spot, e) ? 1u : 0u;
    EXPECT_EQ(found, static_cast<std::size_t>(kMovers));
}

namespace
{

// The sector tree nodes that the rays of `rays` test on `tlas`: the median and the worst over the set.
struct RayNodeCost
{
    double Median = 0.0;
    double Worst = 0.0;
};

RayNodeCost NodeCostOf(const SceneTlas& tlas, const std::vector<Mathematics::WorldRay>& rays)
{
    std::vector<uint32> nodes;
    for (const Mathematics::WorldRay& ray : rays)
    {
        HitsOf(tlas, ray);
        nodes.push_back(tlas.GetNodesVisitedByLastRayForTesting());
    }
    std::sort(nodes.begin(), nodes.end());
    return {static_cast<double>(nodes[nodes.size() / 2]), static_cast<double>(nodes.back())};
}

} // namespace

// Tree quality: after 10,000 patched moves between the four sectors around (512, 512), the rays test
// at most kMedianFactor (median) and kWorstFactor (worst) times the nodes of a fresh build. The worst
// ray gets the wider factor: one parent box over a recent insert can span two clusters.
TEST_F(SceneTlasRequestFixture, TenThousandPatchedMovesKeepRaysNearAFreshBuildsCost)
{
    constexpr int kStill = 8000;
    constexpr int kMovers = 40;
    constexpr int kFrames = 250;
    constexpr int kSampleEvery = 5;
    constexpr double kMedianFactor = 1.5;
    constexpr double kWorstFactor = 2.0;
    std::mt19937 rng(10000u);
    std::uniform_real_distribution<float32> anywhere(262.0f, 762.0f);
    std::uniform_real_distribution<float32> inQuadrant(0.0f, 150.0f);
    ECS::World world;
    for (int i = 0; i < kStill; ++i)
        MakeRealEntity(world, {anywhere(rng), 0.0f, anywhere(rng)});
    // A point of a quadrant: each quadrant's points are 150 m or more from both sector lines, past the
    // hysteresis, so every move into the next quadrant changes the mover's replica set.
    const auto quadrantPoint = [&](int quadrant)
    {
        const float32 x = (quadrant & 1) ? 662.0f + inQuadrant(rng) : 212.0f + inQuadrant(rng);
        const float32 z = (quadrant & 2) ? 662.0f + inQuadrant(rng) : 212.0f + inQuadrant(rng);
        return Mathematics::Vector3{x, 0.0f, z};
    };
    std::vector<ECS::EntityHandle> movers;
    for (int i = 0; i < kMovers; ++i)
        movers.push_back(MakeRealEntity(world, quadrantPoint(i % 4)));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const std::vector<Mathematics::WorldRay> rays = CornerRays();

    const uint64 routedBefore = tlas.GetRoutedRecordCountForTesting();
    double worstMedianRatio = 0.0;
    double worstWorstRatio = 0.0;
    for (int frame = 1; frame <= kFrames; ++frame)
    {
        for (int i = 0; i < kMovers; ++i)
            MoveEntity(world, movers[static_cast<std::size_t>(i)], quadrantPoint((i + frame) % 4));
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        if (frame % kSampleEvery != 0)
            continue;
        SceneTlas fresh;
        fresh.SyncFromRecords(GatherRecords(world));
        const RayNodeCost patched = NodeCostOf(tlas, rays);
        const RayNodeCost built = NodeCostOf(fresh, rays);
        worstMedianRatio = std::max(worstMedianRatio, patched.Median / built.Median);
        worstWorstRatio = std::max(worstWorstRatio, patched.Worst / built.Worst);
    }
    ASSERT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, static_cast<uint64>(kMovers * kFrames));
    ASSERT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    RecordProperty("worstMedianRatio", std::to_string(worstMedianRatio));
    RecordProperty("worstWorstRatio", std::to_string(worstWorstRatio));
    EXPECT_LE(worstMedianRatio, kMedianFactor);
    EXPECT_LE(worstWorstRatio, kWorstFactor);
}

// Tree quality in the worst order for in-place inserts: rows routed one per frame along a line into an
// empty sector, each one past the last, keep the rays' tested nodes within kFactor of a tree freshly
// built from the same records, at every frame.
TEST_F(SceneTlasRequestFixture, RowsRoutedInOrderAlongALineKeepRaysNearAFreshBuildsCost)
{
    constexpr int kRows = 48;
    constexpr double kFactor = 1.5;
    ECS::World world;
    std::vector<ECS::EntityHandle> rows;
    for (int i = 0; i < kRows; ++i)
        rows.push_back(MakeRealEntity(world, {3.0f * static_cast<float32>(i), 0.0f, 40.0f}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const auto linePoint = [](int i) { return Mathematics::Vector3{1600.0f + 2.0f * static_cast<float32>(i), 0.0f, 0.0f}; };
    std::vector<Mathematics::WorldRay> rays;
    for (int i = 0; i < kRows; ++i)
    {
        const Mathematics::Vector3 at = linePoint(i);
        rays.push_back({Mathematics::WorldPosition::FromVector3({at.x, 50.0f, at.z}), {0.0f, -1.0f, 0.0f}});
    }

    double worstRatio = 0.0;
    for (int i = 0; i < kRows; ++i)
    {
        MoveEntity(world, rows[static_cast<std::size_t>(i)], linePoint(i)); // sector (2,0,0)
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        SceneTlas fresh;
        fresh.SyncFromRecords(GatherRecords(world));
        worstRatio = std::max(worstRatio, NodeCostOf(tlas, rays).Median / NodeCostOf(fresh, rays).Median);
    }
    ASSERT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    RecordProperty("worstMedianRatio", std::to_string(worstRatio));
    EXPECT_LE(worstRatio, kFactor);
}

namespace
{

// Rays over sector (0,0,0): straight down on an 80 m grid, and level along x and along z.
std::vector<Mathematics::WorldRay> SectorGridRays()
{
    std::vector<Mathematics::WorldRay> rays;
    for (float32 x = -440.0f; x <= 440.0f; x += 80.0f)
        for (float32 z = -440.0f; z <= 440.0f; z += 80.0f)
            rays.push_back({Mathematics::WorldPosition::FromVector3({x, 50.0f, z}), {0.0f, -1.0f, 0.0f}});
    for (float32 offset = -440.0f; offset <= 440.0f; offset += 160.0f)
    {
        rays.push_back({Mathematics::WorldPosition::FromVector3({-500.0f, 0.0f, offset}), {1.0f, 0.0f, 0.0f}});
        rays.push_back({Mathematics::WorldPosition::FromVector3({offset, 0.0f, -500.0f}), {0.0f, 0.0f, 1.0f}});
    }
    return rays;
}

// A crowd of 300 movers among 3,000 still rows in sector (0,0,0), each bouncing across the square at
// 2 m a frame, for kFrames frames; with `crossingTrain`, six rows also cross x = 512 out of the sector
// and back every 50 frames. Returns the worst median and worst ray ratios against a fresh build.
RayNodeCost CrowdDriftAgainstAFreshBuild(bool crossingTrain)
{
    constexpr int kStill = 3000;
    constexpr int kMovers = 300;
    constexpr int kFrames = 1000;
    constexpr int kSampleEvery = 100;
    constexpr int kTrainEvery = 50;
    std::mt19937 rng(42u);
    std::uniform_real_distribution<float32> anywhere(-450.0f, 450.0f);
    std::uniform_real_distribution<float32> angle(0.0f, 6.2831853f);
    ECS::World world;
    for (int i = 0; i < kStill; ++i)
        MakeRealEntity(world, {anywhere(rng), 0.0f, anywhere(rng)});
    std::vector<ECS::EntityHandle> movers;
    std::vector<Mathematics::Vector3> positions;
    std::vector<Mathematics::Vector3> velocities;
    for (int i = 0; i < kMovers; ++i)
    {
        positions.push_back({anywhere(rng), 0.0f, anywhere(rng)});
        const float32 heading = angle(rng);
        velocities.push_back({2.0f * std::cos(heading), 0.0f, 2.0f * std::sin(heading)});
        movers.push_back(MakeRealEntity(world, positions.back()));
    }
    std::vector<ECS::EntityHandle> train;
    for (int i = 0; crossingTrain && i < 6; ++i)
        train.push_back(MakeRealEntity(world, {380.0f + 3.0f * static_cast<float32>(i), 0.0f, 0.0f}));
    SceneTlas& tlas = GetSceneTlas(world);
    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const std::vector<Mathematics::WorldRay> rays = SectorGridRays();

    RayNodeCost worstRatios;
    for (int frame = 1; frame <= kFrames; ++frame)
    {
        for (std::size_t i = 0; i < movers.size(); ++i)
        {
            Mathematics::Vector3& position = positions[i];
            Mathematics::Vector3& velocity = velocities[i];
            position = position + velocity;
            if (position.x < -450.0f || position.x > 450.0f) velocity.x = -velocity.x;
            if (position.z < -450.0f || position.z > 450.0f) velocity.z = -velocity.z;
            MoveEntity(world, movers[i], position);
        }
        if (crossingTrain && frame % kTrainEvery == 0)
        {
            const float32 x = (frame / kTrainEvery) % 2 == 1 ? 660.0f : 380.0f;
            for (std::size_t i = 0; i < train.size(); ++i)
                MoveEntity(world, train[i], {x + 3.0f * static_cast<float32>(i), 0.0f, 0.0f});
        }
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        if (frame % kSampleEvery != 0 && frame != kTrainEvery)
            continue;
        SceneTlas fresh;
        fresh.SyncFromRecords(GatherRecords(world));
        const RayNodeCost patched = NodeCostOf(tlas, rays);
        const RayNodeCost built = NodeCostOf(fresh, rays);
        worstRatios.Median = std::max(worstRatios.Median, patched.Median / built.Median);
        worstRatios.Worst = std::max(worstRatios.Worst, patched.Worst / built.Worst);
    }
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
    ::testing::Test::RecordProperty("costRebuilds", std::to_string(tlas.GetCostRebuildCountForTesting()));
    return worstRatios;
}

} // namespace

// Tree quality under refits: refits grow the boxes of a sector's tree in place, so a crowd that crosses
// one sector keeps the rays' tested nodes near a fresh build only through the sector's cost bound.
TEST_F(SceneTlasRequestFixture, ACrowdCrossingOneSectorKeepsRaysNearAFreshBuildsCost)
{
    const RayNodeCost ratios = CrowdDriftAgainstAFreshBuild(false);
    RecordProperty("worstMedianRatio", std::to_string(ratios.Median));
    RecordProperty("worstWorstRatio", std::to_string(ratios.Worst));
    EXPECT_LE(ratios.Median, 1.5);
    EXPECT_LE(ratios.Worst, 2.0);
}

// The same crowd while a train crosses out of the sector and back every 50 frames: the crossings patch
// the sector in place, and the cost bound still holds the tree near a fresh build.
TEST_F(SceneTlasRequestFixture, ACrowdWithATrainCrossingOutAndBackKeepsRaysNearAFreshBuildsCost)
{
    const RayNodeCost ratios = CrowdDriftAgainstAFreshBuild(true);
    RecordProperty("worstMedianRatio", std::to_string(ratios.Median));
    RecordProperty("worstWorstRatio", std::to_string(ratios.Worst));
    EXPECT_LE(ratios.Median, 1.5);
    EXPECT_LE(ratios.Worst, 2.0);
}

namespace
{

// A row of the cost-bound layout: its home and the point mirrored through the center of its sector.
struct MirroredRow
{
    ECS::EntityHandle    Row;
    Mathematics::Vector3 Home;
    Mathematics::Vector3 Mirrored;
};

// Sectors (0,0,0) and (1,0,0) with 400 rows each on a 40 m grid. Returns a quarter of the rows of each
// sector: when they go to their mirrored points, their leaf nodes and the nodes above them span the
// sector, so both sectors pass the cost bound in one request.
std::vector<MirroredRow> MakeTwoSectorsForTheCostBound(ECS::World& world)
{
    constexpr int kRowsPerSide = 20;
    std::vector<MirroredRow> rows;
    for (const float32 anchor : {0.0f, 1024.0f})
    {
        for (int i = 0; i < kRowsPerSide; ++i)
            for (int j = 0; j < kRowsPerSide; ++j)
            {
                const float32 x = -380.0f + 40.0f * static_cast<float32>(i);
                const float32 z = -380.0f + 40.0f * static_cast<float32>(j);
                const Mathematics::Vector3 home{anchor + x, 0.0f, z};
                const ECS::EntityHandle row = MakeRealEntity(world, home);
                if ((i + j) % 4 == 0)
                    rows.push_back({row, home, {anchor - x, 0.0f, -z}});
            }
    }
    return rows;
}

// Moves each row of `rows` to its mirrored point, or back to its home.
void MoveMirroredRows(ECS::World& world, const std::vector<MirroredRow>& rows, bool mirrored)
{
    for (const MirroredRow& row : rows)
        MoveEntity(world, row.Row, mirrored ? row.Mirrored : row.Home);
}

// The sector tree nodes that `rays` test, summed over the rays.
uint64 NodesTestedBy(const SceneTlas& tlas, const std::vector<Mathematics::WorldRay>& rays)
{
    uint64 nodes = 0u;
    for (const Mathematics::WorldRay& ray : rays)
    {
        HitsOf(tlas, ray);
        nodes += tlas.GetNodesVisitedByLastRayForTesting();
    }
    return nodes;
}

} // namespace

// The cost bound rebuilds one sector in a request: of two sectors in which a quarter of the rows jump
// across the sector in one frame, one is rebuilt at that request and the other at the next request,
// which finds no change. A request after that rebuilds nothing.
TEST_F(SceneTlasRequestFixture, TheCostBoundRebuildsOneSectorInARequest)
{
    ECS::World world;
    const std::vector<MirroredRow> rows = MakeTwoSectorsForTheCostBound(world);
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    MoveMirroredRows(world, rows, true);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 1u);

    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 2u);

    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 2u);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

// Scene rays bring the tree current through WaitCurrent. A WaitCurrent that finds no change rebuilds the
// sector that stayed over the cost bound. Then no sector is over the bound, and the next one rebuilds nothing.
TEST_F(SceneTlasRequestFixture, AWaitCurrentThatFindsNoChangeRebuildsTheSectorLeftOverTheCostBound)
{
    ECS::World world;
    const std::vector<MirroredRow> rows = MakeTwoSectorsForTheCostBound(world);
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.WaitCurrent(world);

    MoveMirroredRows(world, rows, true);
    tlas.WaitCurrent(world);
    ASSERT_EQ(tlas.GetCostRebuildCountForTesting(), 1u);

    tlas.WaitCurrent(world);
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 2u) << "WaitCurrent ran no idle cost rebuild";

    tlas.WaitCurrent(world);
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 2u);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

// A sector that is over the cost bound when the rows stop moving does not keep its slow tree: requests
// that find no change rebuild it, and the rays over both sectors then test about the nodes of a fresh
// build. With no such rebuild, 30 requests leave a sector at about 18 times its built inner area.
TEST_F(SceneTlasRequestFixture, ASectorLeftOverTheCostBoundIsRebuiltWhileNothingMoves)
{
    constexpr int kIdleRequests = 30;
    constexpr double kFactor = 1.5;
    ECS::World world;
    const std::vector<MirroredRow> rows = MakeTwoSectorsForTheCostBound(world);
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    MoveMirroredRows(world, rows, true);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(tlas.GetCostRebuildCountForTesting(), 1u);

    for (int request = 0; request < kIdleRequests; ++request)
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    std::vector<Mathematics::WorldRay> rays;
    for (const float32 anchor : {0.0f, 1024.0f})
        for (float32 x = -440.0f; x <= 440.0f; x += 80.0f)
            for (float32 z = -440.0f; z <= 440.0f; z += 80.0f)
                rays.push_back({Mathematics::WorldPosition::FromVector3({anchor + x, 50.0f, z}), {0.0f, -1.0f, 0.0f}});
    SceneTlas fresh;
    fresh.SyncFromRecords(GatherRecords(world));
    const uint64 tested = NodesTestedBy(tlas, rays);
    const uint64 built = NodesTestedBy(fresh, rays);
    RecordProperty("nodesTested", std::to_string(tested));
    RecordProperty("nodesOfAFreshBuild", std::to_string(built));
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 2u);
    EXPECT_LE(static_cast<double>(tested), kFactor * static_cast<double>(built));
    for (const Mathematics::Vector3Int key : {Mathematics::Vector3Int{0, 0, 0}, Mathematics::Vector3Int{1, 0, 0}})
        EXPECT_LE(tlas.GetSectorForTesting(key).KeptInnerArea, kFactor * fresh.GetSectorForTesting(key).WalkedInnerArea)
            << "sector (" << key.x << ", " << key.y << ", " << key.z << ")";
}

// On a world with a job system, the cost rebuild of a request that finds no change runs as the request's
// job, and requests after it start no work. WaitCurrent runs no such rebuild after the work that it
// joined, so the refit's request rebuilds one sector and the other waits for the next request.
TEST_F(SceneTlasRequestFixture, AnIdleCostRebuildRunsAsAJobAndLaterIdleRequestsStartNoWork)
{
    JobSystem::WorkStealingThreadPool pool(1);
    ECS::World world;
    world.SetJobSystem(&pool);
    const std::vector<MirroredRow> rows = MakeTwoSectorsForTheCostBound(world);
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.WaitCurrent(world);

    MoveMirroredRows(world, rows, true);
    tlas.WaitCurrent(world);
    ASSERT_EQ(tlas.GetCostRebuildCountForTesting(), 1u) << "WaitCurrent rebuilt more than its refit's sector";

    EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Updating) << "the cost rebuild was not published";
    WaitUntilNoWorkInFlight(tlas);
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 2u);
    for (int request = 0; request < 3; ++request)
    {
        EXPECT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        EXPECT_FALSE(tlas.IsWorkInFlightForTesting()) << "an idle request under the bound started work";
    }
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 2u);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

// A warm request that finds no change and rebuilds a sector left over the cost bound takes no heap
// memory. Each move of the mirrored rows, out and back, puts both sectors over the bound, so each move
// and the request after it rebuild one sector each.
TEST_F(SceneTlasRequestFixture, AWarmIdleCostRebuildAllocatesNothing)
{
    constexpr int kWarmCycles = 3;
    constexpr int kMeasuredCycles = 3;
    ECS::World world;
    const std::vector<MirroredRow> rows = MakeTwoSectorsForTheCostBound(world);
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    for (int cycle = 0; cycle < kWarmCycles; ++cycle)
    {
        for (const bool mirrored : {true, false})
        {
            MoveMirroredRows(world, rows, mirrored);
            ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
            ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        }
    }

    const uint64 rebuildsBefore = tlas.GetCostRebuildCountForTesting();
    uint64 allocationCount = 0u;
    for (int cycle = 0; cycle < kMeasuredCycles; ++cycle)
    {
        for (const bool mirrored : {true, false})
        {
            MoveMirroredRows(world, rows, mirrored);
            ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
            const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
            ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
            allocationCount += allocations.Count();
        }
    }
    EXPECT_EQ(allocationCount, 0u);
    EXPECT_EQ(tlas.GetCostRebuildCountForTesting() - rebuildsBefore, static_cast<uint64>(2 * 2 * kMeasuredCycles))
        << "a move or the idle request after it did not rebuild a sector";
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

namespace
{

// Expects the inner area that sector `key` keeps for the cost bound to equal a fresh sum over its tree.
void ExpectKeptInnerAreaIsFresh(const SceneTlas& tlas, const Mathematics::Vector3Int& key)
{
    constexpr double kRelativeTolerance = 1e-9;
    const SceneTlas::SectorForTesting sector = tlas.GetSectorForTesting(key);
    ASSERT_TRUE(sector.Present) << "sector (" << key.x << ", " << key.y << ", " << key.z << ")";
    EXPECT_NEAR(sector.KeptInnerArea, sector.WalkedInnerArea, kRelativeTolerance * std::max(1.0, sector.WalkedInnerArea))
        << "sector (" << key.x << ", " << key.y << ", " << key.z << ")";
}

} // namespace

// The in-place inserts and removes keep each sector's inner area equal to a fresh sum over its tree: rows
// cross into an occupied sector and an empty one, rows of the occupied one cross out, and the empty one
// ends empty, all within the edit bound and with no cost rebuild.
TEST_F(SceneTlasRequestFixture, InPlaceCrossingsKeepEachSectorsInnerAreaEqualToAFreshSum)
{
    const Mathematics::Vector3Int primary{0, 0, 0};
    const Mathematics::Vector3Int occupied{1, 0, 0};
    const Mathematics::Vector3Int emptied{2, 0, 0};
    ECS::World world;
    for (int i = 0; i < 200; ++i)
        MakeRealEntity(world, {-400.0f + 4.0f * static_cast<float32>(i), 0.0f, -200.0f});
    std::vector<ECS::EntityHandle> grid;
    for (int i = 0; i < 11; ++i)
        for (int j = 0; j < 11; ++j)
            grid.push_back(MakeRealEntity(world, {612.0f + 20.0f * static_cast<float32>(i), 0.0f, -100.0f + 20.0f * static_cast<float32>(j)}));
    std::vector<ECS::EntityHandle> intoOccupied;
    std::vector<ECS::EntityHandle> intoEmptied;
    for (int i = 0; i < 6; ++i)
        intoOccupied.push_back(MakeRealEntity(world, {380.0f, 0.0f, 20.0f * static_cast<float32>(i)}));
    for (int i = 0; i < 3; ++i)
        intoEmptied.push_back(MakeRealEntity(world, {380.0f, 0.0f, -20.0f - 20.0f * static_cast<float32>(i)}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const auto expectAllFresh = [&tlas, &primary, &occupied, &emptied]
    {
        ExpectKeptInnerAreaIsFresh(tlas, primary);
        ExpectKeptInnerAreaIsFresh(tlas, occupied);
        ExpectKeptInnerAreaIsFresh(tlas, emptied);
    };

    // Rows go between the grid's rows of the occupied sector, and into the empty sector.
    for (int i = 0; i < 6; ++i)
        MoveEntity(world, intoOccupied[static_cast<std::size_t>(i)], {622.0f + 20.0f * static_cast<float32>(i), 0.0f, 10.0f});
    for (int i = 0; i < 3; ++i)
        MoveEntity(world, intoEmptied[static_cast<std::size_t>(i)], {1700.0f + 30.0f * static_cast<float32>(i), 0.0f, 10.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(tlas.GetSectorForTesting(occupied).Rows, 127u);
    ASSERT_EQ(tlas.GetSectorForTesting(emptied).Rows, 3u);
    expectAllFresh();

    // Six of the grid's rows cross out into the primary sector.
    for (int i = 0; i < 6; ++i)
        MoveEntity(world, grid[static_cast<std::size_t>(i * 20)], {380.0f, 0.0f, -100.0f - 3.0f * static_cast<float32>(i)});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(tlas.GetSectorForTesting(occupied).Rows, 121u);
    expectAllFresh();

    // The rows that came in go back, and the sector that they alone held ends empty.
    for (int i = 0; i < 6; ++i)
        MoveEntity(world, intoOccupied[static_cast<std::size_t>(i)], {380.0f, 0.0f, 20.0f * static_cast<float32>(i)});
    for (int i = 0; i < 3; ++i)
        MoveEntity(world, intoEmptied[static_cast<std::size_t>(i)], {380.0f, 0.0f, -20.0f - 20.0f * static_cast<float32>(i)});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(tlas.GetSectorForTesting(emptied).Rows, 0u);
    EXPECT_EQ(tlas.GetSectorForTesting(emptied).KeptInnerArea, 0.0);
    expectAllFresh();

    EXPECT_EQ(tlas.GetCostRebuildCountForTesting(), 0u) << "a cost rebuild resets the sum and hides its drift";
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

// A warm frame in which movers cross a sector line between two occupied sectors takes no heap memory:
// the warm-up runs each sector to its edit bound and its rebuild more than once, so the tree storage
// and the routing scratch have their full size before the measured frame.
TEST_F(SceneTlasRequestFixture, AWarmFrameWithSectorCrossingsAllocatesNothing)
{
    constexpr int kMovers = 8;
    constexpr int kWarmCycles = 12;
    ECS::World world;
    for (int i = 0; i < 64; ++i)
    {
        MakeRealEntity(world, {300.0f + 2.0f * static_cast<float32>(i), 0.0f, 0.0f});
        MakeRealEntity(world, {700.0f + 2.0f * static_cast<float32>(i), 0.0f, 0.0f});
    }
    std::vector<ECS::EntityHandle> movers;
    for (int i = 0; i < kMovers; ++i)
        movers.push_back(MakeRealEntity(world, {380.0f, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    // Each side is past the hysteresis from the other, so each move routes every mover.
    const auto moveAll = [&world, &movers](float32 x)
    {
        for (int i = 0; i < kMovers; ++i)
            MoveEntity(world, movers[static_cast<std::size_t>(i)], {x, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)});
    };
    for (int cycle = 0; cycle < kWarmCycles; ++cycle)
    {
        moveAll(660.0f);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        moveAll(380.0f);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    }

    moveAll(660.0f);
    const uint64 routedBefore = tlas.GetRoutedRecordCountForTesting();
    const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, static_cast<uint64>(kMovers))
        << "the frame did not route the movers";
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

namespace
{

const Mathematics::BoundingBox kRecordedHall{{0.0f, 5.0f, 0.0f}, {20.0f, 5.0f, 20.0f}};

// A renderable that waits for its model: it has no LocalBounds.
ECS::EntityHandle MakeWaitingEntity(ECS::World& world, const Mathematics::Vector3& position)
{
    const ECS::EntityHandle entity = MakeRealEntity(world, position);
    world.RemoveComponentImmediate<Components::LocalBounds>(entity);
    return entity;
}

// How many leaves a ray straight down at (x, z) enters.
uint32 LeavesUnder(const SceneTlas& tlas, float32 x, float32 z)
{
    uint32 leaves = 0;
    const Mathematics::Ray3D down{{x, 50.0f, z}, {0.0f, -1.0f, 0.0f}};
    tlas.TraverseRay(ToWorldRay(down), {}, [&leaves](const TlasInstance&, float32, float32) { ++leaves; return true; });
    return leaves;
}

} // namespace

// The box that somebody recorded for an entity with no LocalBounds is the box of its leaf until it is dropped. The
// entity's own LocalBounds win.
TEST_F(SceneTlasRequestFixture, ARecordedBoxStandsInForMissingLocalBounds)
{
    ECS::World world;
    const ECS::EntityHandle hall = MakeWaitingEntity(world, {0.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(LeavesUnder(tlas, 15.0f, 0.0f), 0u);

    tlas.SetRecordedBounds(world, hall, kRecordedHall);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(LeavesUnder(tlas, 15.0f, 0.0f), 1u);
    ASSERT_NE(tlas.RayBounds(world, hall), nullptr);
    EXPECT_EQ(tlas.RayBounds(world, hall)->Box.halfExtents.x, kRecordedHall.halfExtents.x);

    Components::LocalBounds own{};
    own.Box = {{0.0f, 0.0f, 0.0f}, {2.0f, 2.0f, 2.0f}};
    world.AddComponentImmediate(hall, own);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(LeavesUnder(tlas, 15.0f, 0.0f), 0u) << "the recorded box won over the entity's own";
    EXPECT_EQ(LeavesUnder(tlas, 1.5f, 0.0f), 1u);

    world.RemoveComponentImmediate<Components::LocalBounds>(hall);
    tlas.DropRecordedBounds(hall);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(LeavesUnder(tlas, 15.0f, 0.0f), 0u);
    EXPECT_EQ(tlas.RayBounds(world, hall), nullptr);
    EXPECT_EQ(tlas.GetRecordedBoundsForTesting().Boxes, 0u);
}

// The recorded box is mostly the same box that the bind gives. The leaf does not move, but a ray through it hits
// triangles from now on, so whoever compares versions, or asks for changes at the place, must see the bind, once.
TEST_F(SceneTlasRequestFixture, ABindWithTheRecordedBoxIsOneChangeAtItsPlace)
{
    const Mathematics::AABB atTheHall{{-1.0f, -1.0f, -1.0f}, {1.0f, 1.0f, 1.0f}};
    const Mathematics::WorldPosition farAway = Mathematics::WorldPosition::FromVector3({500.0f, 0.0f, 0.0f});
    ECS::World world;
    const ECS::EntityHandle hall = MakeWaitingEntity(world, {0.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.SetRecordedBounds(world, hall, kRecordedHall);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 beforeTheBind = tlas.Version();

    Components::LocalBounds own{};
    own.Box = kRecordedHall;
    world.AddComponentImmediate(hall, own);
    world.GetComponentForWrite<Components::MeshRenderer>(hall)->meshGpuHandleId = 1u;
    tlas.DropRecordedBounds(hall);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const uint64 afterTheBind = tlas.Version();
    EXPECT_NE(afterTheBind, beforeTheBind);
    EXPECT_TRUE(tlas.HasChangedIn({}, atTheHall, beforeTheBind));
    EXPECT_FALSE(tlas.HasChangedIn(farAway, atTheHall, beforeTheBind));

    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(tlas.Version(), afterTheBind);
}

// While many models load, a frame that brings no box and no bind costs the tree nothing: no memory, no refit, no list
// that grows.
TEST_F(SceneTlasRequestFixture, ManyRecordedBoxesAtRestAllocateNothingAndDoNotGrow)
{
    constexpr int kWaiting = 5000;
    constexpr int kFrames = 64;
    ECS::World world;
    SceneTlas& tlas = GetSceneTlas(world);
    std::vector<ECS::EntityHandle> waiting;
    for (int i = 0; i < kWaiting; ++i)
        waiting.push_back(MakeWaitingEntity(
            world, {50.0f * static_cast<float32>(i % 100), 0.0f, 50.0f * static_cast<float32>(i / 100)}));
    tlas.WaitCurrent(world);
    for (const ECS::EntityHandle entity : waiting)
        tlas.SetRecordedBounds(world, entity, kRecordedHall);
    tlas.WaitCurrent(world);
    ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&] {
        return tlas.RequestCurrent(world) == SceneTlas::Readiness::Ready && LeavesUnder(tlas, 15.0f, 0.0f) == 1u;
    }));
    const uint64 version = tlas.Version();
    const uint64 refits = tlas.GetRefitLeafCountForTesting();

    uint32 leaves = 0;
    const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
    for (int frame = 0; frame < kFrames; ++frame)
    {
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        leaves += LeavesUnder(tlas, 15.0f, 0.0f);
    }
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_EQ(leaves, static_cast<uint32>(kFrames));
    EXPECT_EQ(tlas.Version(), version);
    EXPECT_EQ(tlas.GetRefitLeafCountForTesting(), refits);
    EXPECT_EQ(tlas.GetRecordedBoundsForTesting().Boxes, static_cast<std::size_t>(kWaiting));
    EXPECT_EQ(tlas.GetRecordedBoundsForTesting().WaitingChanges, 0u);
}

// A game that casts no ray makes no request, and nothing else empties the list of changed boxes. The list is bounded,
// and the first ray after it still finds every box.
TEST_F(SceneTlasRequestFixture, ChangedBoxesWaitInABoundedListWhileNobodyAsksTheTree)
{
    constexpr std::size_t kMaxWaitingChanges = 4096;
    ECS::World world;
    const ECS::EntityHandle first = MakeWaitingEntity(world, {0.0f, 0.0f, 0.0f});
    const ECS::EntityHandle last = MakeWaitingEntity(world, {200.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    tlas.SetRecordedBounds(world, first, kRecordedHall);
    for (std::size_t change = 0; change < 2 * kMaxWaitingChanges; ++change)
    {
        tlas.SetRecordedBounds(world, last, kRecordedHall);
        ASSERT_LE(tlas.GetRecordedBoundsForTesting().WaitingChanges, kMaxWaitingChanges);
    }

    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(LeavesUnder(tlas, 15.0f, 0.0f), 1u);
    EXPECT_EQ(LeavesUnder(tlas, 215.0f, 0.0f), 1u);
    EXPECT_EQ(tlas.GetRecordedBoundsForTesting().WaitingChanges, 0u);
}

// A world that is reset hands out the old handles again: an entity of the next scene must not get the box of the last.
TEST_F(SceneTlasRequestFixture, AWorldResetLeavesNoRecordedBox)
{
    ECS::World world;
    const ECS::EntityHandle before = MakeWaitingEntity(world, {0.0f, 0.0f, 0.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    tlas.SetRecordedBounds(world, before, kRecordedHall);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(LeavesUnder(tlas, 15.0f, 0.0f), 1u);

    world.Clear();
    MakeWaitingEntity(world, {0.0f, 0.0f, 0.0f});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    EXPECT_EQ(LeavesUnder(tlas, 15.0f, 0.0f), 0u);
    EXPECT_EQ(LeavesUnder(tlas, 0.0f, 0.0f), 1u);
    EXPECT_EQ(tlas.GetRecordedBoundsForTesting().Boxes, 0u);
}

// A warm move of a row 1,000 m away into a sector that holds nothing else, and back, takes no heap
// memory: the sector that the move back empties keeps its storage for the next move away.
TEST_F(SceneTlasRequestFixture, AWarmMoveIntoAnEmptySectorAndBackAllocatesNothing)
{
    constexpr int kWarmCycles = 12;
    ECS::World world;
    for (int i = 0; i < 64; ++i)
        MakeRealEntity(world, {2.0f * static_cast<float32>(i), 0.0f, 0.0f});
    const ECS::EntityHandle row = MakeRealEntity(world, {10.0f, 0.0f, 30.0f});
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    for (int cycle = 0; cycle < kWarmCycles; ++cycle)
    {
        MoveEntity(world, row, {1010.0f, 0.0f, 30.0f});
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        MoveEntity(world, row, {10.0f, 0.0f, 30.0f});
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    }

    const uint64 routedBefore = tlas.GetRoutedRecordCountForTesting();
    MoveEntity(world, row, {1010.0f, 0.0f, 30.0f});
    uint64 away = 0u;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        away = allocations.Count();
    }
    MoveEntity(world, row, {10.0f, 0.0f, 30.0f});
    uint64 back = 0u;
    {
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        back = allocations.Count();
    }
    EXPECT_EQ(away, 0u);
    EXPECT_EQ(back, 0u);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, 2u) << "the moves were not routed";
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

// After a row tours six empty sectors in order, warm trips far into the third to the sixth sector and
// back take no heap memory: the routing keeps the four sectors that were emptied last.
TEST_F(SceneTlasRequestFixture, AWarmTripIntoTheSectorsEmptiedLastAllocatesNothing)
{
    constexpr int kTourSectors = 6;
    constexpr int kWarmTours = 3;
    constexpr int kMeasuredCycles = 3;
    ECS::World world;
    for (int i = 0; i < 64; ++i)
        MakeRealEntity(world, {2.0f * static_cast<float32>(i), 0.0f, 0.0f});
    const Mathematics::Vector3 home{10.0f, 0.0f, 30.0f};
    const ECS::EntityHandle row = MakeRealEntity(world, home);
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    const auto inSector = [](int sector) { return Mathematics::Vector3{1024.0f * static_cast<float32>(sector) + 10.0f, 0.0f, 30.0f}; };
    for (int tour = 0; tour < kWarmTours; ++tour)
    {
        for (int sector = 1; sector <= kTourSectors; ++sector)
        {
            MoveEntity(world, row, inSector(sector));
            ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        }
        MoveEntity(world, row, home);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    }

    const uint64 routedBefore = tlas.GetRoutedRecordCountForTesting();
    uint64 allocationCount = 0u;
    for (const int sector : {kTourSectors - 3, kTourSectors - 2, kTourSectors - 1, kTourSectors})
    {
        for (int cycle = 0; cycle < kMeasuredCycles; ++cycle)
        {
            for (const Mathematics::Vector3& to : {inSector(sector), home})
            {
                MoveEntity(world, row, to);
                const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
                ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
                allocationCount += allocations.Count();
            }
        }
    }
    EXPECT_EQ(allocationCount, 0u);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, static_cast<uint64>(2 * 4 * kMeasuredCycles))
        << "the moves were not routed";
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

// A sector holds leaf storage for the rows that it held, not for the largest sector that its thread
// built: 17 rows cross from a sector of 2,017 rows into an empty sector, which the edit bound rebuilds,
// and back, and the kept empty sector holds storage for at most twice 17 leaves.
TEST_F(SceneTlasRequestFixture, AKeptEmptySectorHoldsLeafStorageForItsOwnRows)
{
    constexpr int kMovers = 17;
    const Mathematics::Vector3Int visited{1, 0, 0};
    ECS::World world;
    for (int i = 0; i < 50; ++i)
        for (int j = 0; j < 40; ++j)
            MakeRealEntity(world, {-400.0f + 16.0f * static_cast<float32>(i), 0.0f, -400.0f + 20.0f * static_cast<float32>(j)});
    std::vector<ECS::EntityHandle> movers;
    for (int i = 0; i < kMovers; ++i)
        movers.push_back(MakeRealEntity(world, {380.0f, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    for (int i = 0; i < kMovers; ++i)
        MoveEntity(world, movers[static_cast<std::size_t>(i)], {660.0f, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_EQ(tlas.GetSectorForTesting(visited).Rows, static_cast<uint64>(kMovers));
    for (int i = 0; i < kMovers; ++i)
        MoveEntity(world, movers[static_cast<std::size_t>(i)], {380.0f, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    const SceneTlas::SectorForTesting sector = tlas.GetSectorForTesting(visited);
    ASSERT_TRUE(sector.Present) << "the emptied sector was not kept";
    EXPECT_EQ(sector.Rows, 0u);
    EXPECT_LE(sector.LeafCapacity, static_cast<uint64>(2 * kMovers));
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

// A sector that its rebuild empties leaves the tree over the occupied sectors in the same request: 20
// rows leave the middle one of three sectors in one request, so the edit bound sends the last removals
// to the rebuild, and a ray along the three sectors then tests two sectors.
TEST_F(SceneTlasRequestFixture, ASectorEmptiedThroughItsRebuildLeavesTheTreeOverTheSectors)
{
    constexpr int kRows = 20;
    const Mathematics::Vector3Int middle{1, 0, 0};
    ECS::World world;
    const ECS::EntityHandle nearRow = MakeRealEntity(world, {-300.0f, 0.0f, 0.0f});
    const ECS::EntityHandle farRow = MakeRealEntity(world, {2300.0f, 0.0f, 0.0f});
    std::vector<ECS::EntityHandle> rows;
    for (int i = 0; i < kRows; ++i)
        rows.push_back(MakeRealEntity(world, {1024.0f, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);

    for (int i = 0; i < kRows; ++i)
        MoveEntity(world, rows[static_cast<std::size_t>(i)], {300.0f, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)});
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    ASSERT_TRUE(tlas.GetSectorForTesting(middle).Present) << "the emptied sector was not kept";
    ASSERT_EQ(tlas.GetSectorForTesting(middle).Rows, 0u);

    const std::vector<RayHit> hits = HitsOf(tlas, {Mathematics::WorldPosition::FromVector3({-500.0f, 0.0f, 0.0f}), {1.0f, 0.0f, 0.0f}});
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_EQ(hits[0].Entity, nearRow);
    EXPECT_EQ(hits[1].Entity, farRow);
    EXPECT_EQ(tlas.GetSectorsVisitedByLastRayForTesting(), 2u);
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
}

// Warm crossings among sectors of unequal size take no heap memory: 17 movers cross between a sector of
// 2,000 rows and one of 40 each frame, so both sectors are rebuilt. The 120 frames include runs of the
// debug leaf validator, which runs on each 64th request that finds no change.
TEST_F(SceneTlasRequestFixture, AWarmFrameWithCrossingsAmongSectorsOfUnequalSizeAllocatesNothing)
{
    constexpr int kMovers = 17;
    constexpr int kWarmFrames = 600;
    constexpr int kMeasuredFrames = 120;
    ECS::World world;
    for (int i = 0; i < 50; ++i)
        for (int j = 0; j < 40; ++j)
            MakeRealEntity(world, {-400.0f + 16.0f * static_cast<float32>(i), 0.0f, -400.0f + 20.0f * static_cast<float32>(j)});
    for (int i = 0; i < 40; ++i)
        MakeRealEntity(world, {800.0f + 2.0f * static_cast<float32>(i), 0.0f, 300.0f});
    std::vector<ECS::EntityHandle> movers;
    for (int i = 0; i < kMovers; ++i)
        movers.push_back(MakeRealEntity(world, {380.0f, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)}));
    SceneTlas& tlas = GetSceneTlas(world);
    ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    // Each side is past the hysteresis from the other, so each frame routes every mover.
    const auto moveAll = [&world, &movers](int frame)
    {
        const float32 x = frame % 2 == 0 ? 380.0f : 660.0f;
        for (int i = 0; i < kMovers; ++i)
            MoveEntity(world, movers[static_cast<std::size_t>(i)], {x, 0.0f, 10.0f + 2.0f * static_cast<float32>(i)});
    };
    for (int frame = 1; frame <= kWarmFrames; ++frame)
    {
        moveAll(frame);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
    }

    uint64 allocationCount = 0u;
    int framesWithAllocations = 0;
    for (int frame = kWarmFrames + 1; frame <= kWarmFrames + kMeasuredFrames; ++frame)
    {
        moveAll(frame);
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        ASSERT_EQ(tlas.RequestCurrent(world), SceneTlas::Readiness::Ready);
        allocationCount += allocations.Count();
        framesWithAllocations += allocations.Count() > 0u ? 1 : 0;
    }
    RecordProperty("framesWithAllocations", std::to_string(framesWithAllocations));
    EXPECT_EQ(allocationCount, 0u) << "in " << framesWithAllocations << " of " << kMeasuredFrames << " frames";
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u);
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
    const uint64 scans = SceneTlasTestAccess::RefitScanCount(tlas);
    tlas.WaitCurrent(world);
    EXPECT_FALSE(tlas.IsWorkInFlightForTesting());
    EXPECT_EQ(tlas.GetReconcileCountForTesting(), 1u) << "the joined refit was redone as a reconcile";
    EXPECT_EQ(SceneTlasTestAccess::RefitScanCount(tlas), scans);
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
    const uint64 before = tlas.Version();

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
    EXPECT_TRUE(HasChangedAt(tlas, {900.0f, 0.0f, 900.0f}, before)) << "work that did not end told where it changed the tree";
}

// I5: answers after on-demand requests equal a reference reconciled each frame, through random motion,
// spawns and despawns inside one sector, for every live entity and every probe of a grid over the
// field. PatchedAnswersMatchAReferenceReconciledEveryFrame covers sector crossings.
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

// Dedup correctness lock: a same-window destroy +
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
// These drive SceneTlas::SyncEntities with a World-wired thread pool, so a genuine fork happens in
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

// Scripted motion over many frames (movers, a spawn, sector crossings, straddlers of two sectors, candidates that come
// twice) gives two instances, one refit Serial and one Parallel with a forced fork, memcmp-identical trees after every
// frame. They tell the same places as changed.
TEST_F(SceneTlasParallelFixture, ParallelRefitMatchesSerialByteIdentical)
{
    ECS::World world;
    world.SetJobSystem(&m_Pool);

    SceneTlas tlasSerial;
    tlasSerial.SetParallelRefitChunkCountForTesting(1);  // the serial loop
    SceneTlas tlasParallel;
    tlasParallel.SetParallelRefitChunkCountForTesting(5);  // force a genuine fork

    auto entities = MakeParallelWorkload(world, 300);
    auto records = GatherRecords(world);
    tlasSerial.SyncFromRecords(records);
    tlasParallel.SyncFromRecords(records);

    std::vector<uint8> snapSerial;
    std::vector<uint8> snapParallel;
    std::size_t told = 0;
    std::size_t notTold = 0;
    for (int frame = 0; frame < 6; ++frame)
    {
        const uint64 serialBefore = tlasSerial.Version();
        const uint64 parallelBefore = tlasParallel.Version();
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
        const auto rs = tlasSerial.SyncEntities(world, candidates);
        const auto rp = tlasParallel.SyncEntities(world, candidates);
        EXPECT_FALSE(rs.NeedsReconcile) << "frame " << frame;
        EXPECT_FALSE(rp.NeedsReconcile) << "frame " << frame;

        tlasSerial.SnapshotTreeForTesting(snapSerial);
        tlasParallel.SnapshotTreeForTesting(snapParallel);
        ASSERT_EQ(snapSerial.size(), snapParallel.size()) << "frame " << frame;
        ASSERT_EQ(std::memcmp(snapSerial.data(), snapParallel.data(), snapSerial.size()), 0)
            << "serial/parallel tree divergence at frame " << frame;
        for (const ECS::EntityHandle entity : entities)
        {
            const Mathematics::Vector3 at = PositionOf(world, entity);
            const bool inSerial = HasChangedAt(tlasSerial, at, serialBefore);
            ++(inSerial ? told : notTold);
            ASSERT_EQ(HasChangedAt(tlasParallel, at, parallelBefore), inSerial) << "frame " << frame;
        }
    }
    EXPECT_GT(told, 0u) << "no place was told as changed: the check proves nothing";
    EXPECT_GT(notTold, 0u) << "every place was told as changed: the check proves nothing";
    EXPECT_GT(tlasSerial.GetRoutedRecordCountForTesting(), tlasSerial.GetReconcileCountForTesting() * 300u)
        << "no frame routed a sector crossing";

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
            tlas.SyncEntities(world, candidates);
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

// Merge: a sector-crossing mover whose candidate lands in the LAST chunk is
// still routed after the merge of the chunks' route lists.
TEST_F(SceneTlasParallelFixture, ParallelSectorCrossingInTheLastChunkIsRouted)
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

    const uint64 routedBefore = tlas.GetRoutedRecordCountForTesting();
    const auto result = tlas.SyncEntities(world, entities);
    EXPECT_FALSE(result.NeedsReconcile);
    EXPECT_EQ(tlas.GetRoutedRecordCountForTesting() - routedBefore, 1u)
        << "crossing in the last chunk was lost by the merge";
    EXPECT_EQ(CubeHitCount(tlas, {580.0f, 0.0f, 10.0f}, 1.0f, crosser), 1);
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
    tlas.SyncEntities(world, candidates);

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
