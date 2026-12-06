// GPUScene::UpdateInstances (batched row writes for bulk motion).
//
// The batch must be observationally identical to calling UpdateInstance for
// each write in span order: the same rows, the same scatter-hot mirror, the
// same BatchRegistry counts, and the same rows uploaded on the next flush —
// exactly the rows whose bytes changed, however the caller splits the row
// phase across threads.

#include <gtest/gtest.h>

#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Rendering/Core/BatchRegistry.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Mathematics/Geometry.h"
#include "Types/FunctionRef.h"

#include "EngineLogCapture.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

GPUInstance MakeRow(uint32_t i)
{
    GPUInstance instance{};
    instance.materialIndex = 1u + (i % 4u);
    instance.meshIndex = 10u + (i % 3u);
    instance.boundingRadius = 1.0f;
    instance.transform = Matrix4x4::Translation({static_cast<float>(i), 0.0f, 0.0f});
    return instance;
}

// Runs the ranges as jobs on a pool of one worker per range, submitted last range
// first, so the row phase is exercised out of span order and concurrently.
void RunRangesConcurrentlyInReverse(size_t count, FunctionRef<void(size_t, size_t)> body)
{
    constexpr size_t kRanges = 5;
    JobSystem::WorkStealingThreadPool pool{kRanges};
    const size_t step = (count + kRanges - 1) / kRanges;
    std::vector<JobSystem::TaskHandle> running;
    for (size_t r = kRanges; r-- > 0;)
    {
        const size_t begin = std::min(count, r * step);
        const size_t end = std::min(count, begin + step);
        if (begin < end)
            running.push_back(pool.Submit([&body, begin, end] { body(begin, end); }));
    }
    for (JobSystem::TaskHandle& job : running)
        job.Wait();
}

class GPUSceneUpdateInstancesTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    void TearDown() override
    {
        if (m_Device)
            m_Device->Shutdown();
    }

    // A scene of `count` rows whose upload ring has converged (every in-flight
    // slot flushed), so the next flush uploads only what changes after this.
    std::unique_ptr<GPUScene> MakeConvergedScene(uint32_t count)
    {
        auto scene = std::make_unique<GPUScene>(m_Device.get());
        EXPECT_TRUE(scene->Initialize(4096u, 256u));
        for (uint32_t i = 0; i < count; ++i)
            scene->AddInstance(MakeRow(i));
        for (uint32_t frame = 0; frame < m_Device->GetFramesInFlight() + 1u; ++frame)
        {
            scene->AdvanceFrameSlot();
            scene->FlushGPUBuffers();
        }
        return scene;
    }

    std::unique_ptr<IDevice> m_Device;
};

// Writes that move a third of the rows, rewrite a few rows with identical
// bytes, and change a few rows' batch keys (material, mesh, mirrored winding).
// The three sets take disjoint residues mod 3, so every index appears once.
std::vector<GPUScene::InstanceWrite> MakeWrites(uint32_t count)
{
    std::vector<GPUScene::InstanceWrite> writes;
    for (uint32_t i = 0; i < count; i += 3u)
    {
        GPUScene::InstanceWrite write{i, MakeRow(i)};
        write.Instance.transform = Matrix4x4::Translation({static_cast<float>(i), 5.0f, 0.0f});
        writes.push_back(write);
    }
    for (uint32_t i = 1u; i < count; i += 3u * 97u)
        writes.push_back({i, MakeRow(i)}); // identical bytes: must stay clean
    for (uint32_t i = 2u; i < count; i += 3u * 61u)
    {
        GPUScene::InstanceWrite write{i, MakeRow(i)};
        write.Instance.materialIndex = 9u;
        write.Instance.meshIndex = 20u;
        write.Instance.flags |= kInstanceFlagMirrored;
        writes.push_back(write);
    }
    return writes;
}

TEST_F(GPUSceneUpdateInstancesTest, BatchEqualsPerWriteUpdates)
{
    constexpr uint32_t kCount = 1500u;
    auto perWrite = MakeConvergedScene(kCount);
    auto batched = MakeConvergedScene(kCount);
    const std::vector<GPUScene::InstanceWrite> writes = MakeWrites(kCount);

    for (const auto& write : writes)
        perWrite->UpdateInstance(write.InstanceIndex, write.Instance);
    batched->UpdateInstances(writes, RunRangesConcurrentlyInReverse);

    const auto& a = perWrite->GetInstances();
    const auto& b = batched->GetInstances();
    ASSERT_EQ(a.size(), b.size());
    EXPECT_EQ(0, std::memcmp(a.data(), b.data(), a.size() * sizeof(GPUInstance))) << "rows differ";
    const auto& ha = perWrite->GetScatterHot();
    const auto& hb = batched->GetScatterHot();
    ASSERT_EQ(ha.size(), hb.size());
    EXPECT_EQ(0, std::memcmp(ha.data(), hb.data(), ha.size() * sizeof(GPUInstanceScatterHot)))
        << "scatter-hot mirror differs";
    EXPECT_EQ(perWrite->GetBatchRegistry().Counts(), batched->GetBatchRegistry().Counts())
        << "batch registry counts differ";

    // The next flush uploads the same bytes on both paths.
    const uint64_t perWriteBefore = perWrite->GetInstanceUploadBytesTotal();
    const uint64_t batchedBefore = batched->GetInstanceUploadBytesTotal();
    perWrite->AdvanceFrameSlot();
    perWrite->FlushGPUBuffers();
    batched->AdvanceFrameSlot();
    batched->FlushGPUBuffers();
    EXPECT_EQ(perWrite->GetInstanceUploadBytesTotal() - perWriteBefore,
              batched->GetInstanceUploadBytesTotal() - batchedBefore);
}

// I1: after a batch, the next flush uploads exactly the rows whose bytes
// changed — the moved and re-keyed rows — and none of the unmoved ones, and
// the flushed slot's buffer then holds every row as the scene does: a missed
// or misplaced dirty bit leaves a stale row there.
TEST_F(GPUSceneUpdateInstancesTest, FlushUploadsExactlyTheChangedRows)
{
    constexpr uint32_t kCount = 1500u;
    auto scene = MakeConvergedScene(kCount);
    const std::vector<GPUScene::InstanceWrite> writes = MakeWrites(kCount);
    uint64_t changedRows = 0;
    for (const auto& write : writes)
        if (std::memcmp(&scene->GetInstances()[write.InstanceIndex], &write.Instance, sizeof(GPUInstance)) != 0)
            ++changedRows;
    ASSERT_GT(changedRows, 0u);
    ASSERT_LT(changedRows, writes.size()) << "the identical-bytes writes are part of the test";

    scene->UpdateInstances(writes, RunRangesConcurrentlyInReverse);
    const uint64_t before = scene->GetInstanceUploadBytesTotal();
    scene->AdvanceFrameSlot();
    scene->FlushGPUBuffers();
    const uint64_t rowBytes =
        sizeof(GPUInstance) + (scene->IsScatterHotEnabled() ? sizeof(GPUInstanceScatterHot) : 0u);
    EXPECT_EQ(scene->GetInstanceUploadBytesTotal() - before, changedRows * rowBytes);

    const std::vector<GPUInstance>& rows = scene->GetInstances();
    const BufferHandle buffer = scene->GetInstanceBuffer();
    const auto* uploaded = static_cast<const GPUInstance*>(m_Device->MapBuffer(buffer));
    ASSERT_NE(uploaded, nullptr) << "the instance buffer is not host-visible";
    size_t staleRows = 0;
    size_t firstStale = rows.size();
    for (size_t i = 0; i < rows.size(); ++i)
    {
        if (std::memcmp(&uploaded[i], &rows[i], sizeof(GPUInstance)) != 0)
        {
            ++staleRows;
            firstStale = std::min(firstStale, i);
        }
    }
    m_Device->UnmapBuffer(buffer);
    EXPECT_EQ(staleRows, 0u) << "the flushed slot differs from the scene, first at row " << firstStale;
}

// A write whose index is past the scene is reported and skipped; the rest of
// the batch applies as per-write updates would.
TEST_F(GPUSceneUpdateInstancesTest, IndexPastTheSceneIsReportedAndSkipped)
{
    constexpr uint32_t kCount = 300u;
    auto perWrite = MakeConvergedScene(kCount);
    auto batched = MakeConvergedScene(kCount);
    std::vector<GPUScene::InstanceWrite> writes = MakeWrites(kCount);
    writes.insert(writes.begin() + static_cast<std::ptrdiff_t>(writes.size() / 2), {kCount + 7u, MakeRow(0u)});

    for (const auto& write : writes)
        if (write.InstanceIndex < kCount)
            perWrite->UpdateInstance(write.InstanceIndex, write.Instance);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        batched->UpdateInstances(writes, RunRangesConcurrentlyInReverse);
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Invalid instance index " + std::to_string(kCount + 7u)), 1u);
    const auto& a = perWrite->GetInstances();
    const auto& b = batched->GetInstances();
    ASSERT_EQ(a.size(), b.size());
    EXPECT_EQ(0, std::memcmp(a.data(), b.data(), a.size() * sizeof(GPUInstance))) << "rows differ";
    EXPECT_EQ(perWrite->GetBatchRegistry().Counts(), batched->GetBatchRegistry().Counts());
}

// A row whose bounding sphere has the given center and radius in sector (0,0,0).
GPUInstance MakeBoundsRow(const Vector3& center, float radius)
{
    GPUInstance instance = MakeRow(0u);
    instance.boundingCenter = center;
    instance.boundingRadius = radius;
    return instance;
}

// The scene's world box from one read, and the number of row rescans that read made.
struct BoundsReading
{
    Mathematics::AABB Box = Mathematics::AABB::Empty();
    uint64_t Rescans = 0;
};

BoundsReading ReadWorldBounds(const GPUScene& scene)
{
    BoundsReading reading;
    const uint64_t before = scene.GetInstanceBoundsRescanCount();
    if (!scene.GetInstancesWorldBounds(reading.Box.min, reading.Box.max))
        reading.Box = Mathematics::AABB::Empty();
    reading.Rescans = scene.GetInstanceBoundsRescanCount() - before;
    return reading;
}

// Rows on the six faces of the box [-11, 11]^3 and one row inside it. Only the rewrite or the
// removal of a row whose old box touched a face makes the next read rescan the rows.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsRescanOnlyWhenABoxOnAFaceChanges)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(64u, 16u));
    const Vector3 faceCenters[] = {{-10, 0, 0}, {10, 0, 0}, {0, -10, 0}, {0, 10, 0}, {0, 0, -10}, {0, 0, 10}};
    for (const Vector3& center : faceCenters)
        scene.AddInstance(MakeBoundsRow(center, 1.0f));
    const uint32_t inside = scene.AddInstance(MakeBoundsRow({0, 0, 0}, 1.0f));
    ASSERT_EQ(ReadWorldBounds(scene).Box, (Mathematics::AABB{{-11, -11, -11}, {11, 11, 11}}));

    scene.UpdateInstance(inside, MakeBoundsRow({2, 3, 1}, 1.0f));
    BoundsReading reading = ReadWorldBounds(scene);
    EXPECT_EQ(reading.Rescans, 0u) << "a row inside the box moved inside it";
    EXPECT_EQ(reading.Box, (Mathematics::AABB{{-11, -11, -11}, {11, 11, 11}}));

    GPUInstance minFaceRow = MakeBoundsRow(faceCenters[0], 1.0f);
    minFaceRow.materialIndex = 3u;
    scene.UpdateInstance(0u, minFaceRow);
    EXPECT_EQ(ReadWorldBounds(scene).Rescans, 0u) << "a row on a face changed only its material";

    const uint32_t added = scene.AddInstance(MakeBoundsRow({0, 0, 20}, 1.0f));
    reading = ReadWorldBounds(scene);
    EXPECT_EQ(reading.Rescans, 0u) << "a row was added";
    EXPECT_EQ(reading.Box, (Mathematics::AABB{{-11, -11, -11}, {11, 11, 21}}));

    GPUScene::InstanceWrite insideMove{inside, MakeBoundsRow({-3, 0, 0}, 1.0f)};
    GPUScene::InstanceWrite maxFaceTransform{1u, MakeBoundsRow(faceCenters[1], 1.0f)};
    maxFaceTransform.Instance.transform = Matrix4x4::Translation({0.0f, 4.0f, 0.0f});
    const GPUScene::InstanceWrite batch[] = {insideMove, maxFaceTransform};
    scene.UpdateInstances(batch, RunRangesConcurrentlyInReverse);
    EXPECT_EQ(ReadWorldBounds(scene).Rescans, 0u) << "a batch moved an inside row and changed a face row's transform";

    scene.UpdateInstance(added, MakeBoundsRow({0, 0, 0}, 1.0f));
    reading = ReadWorldBounds(scene);
    EXPECT_EQ(reading.Rescans, 1u) << "the row on the max z face moved inward";
    EXPECT_EQ(reading.Box, (Mathematics::AABB{{-11, -11, -11}, {11, 11, 11}}));

    scene.RemoveInstance(0u);
    reading = ReadWorldBounds(scene);
    EXPECT_EQ(reading.Rescans, 1u) << "the row on the min x face was removed";
    EXPECT_EQ(reading.Box, (Mathematics::AABB{{-4, -11, -11}, {11, 11, 11}}));

    const GPUScene::InstanceWrite maxFaceMove[] = {{1u, MakeBoundsRow({0, 0, 0}, 1.0f)}};
    scene.UpdateInstances(maxFaceMove, RunRangesConcurrentlyInReverse);
    reading = ReadWorldBounds(scene);
    EXPECT_EQ(reading.Rescans, 1u) << "a batch moved the row on the max x face inward";
    EXPECT_EQ(reading.Box, (Mathematics::AABB{{-4, -11, -11}, {1, 11, 11}}));
    scene.Shutdown();
}

// The removal of the only row empties the box, and the next added row alone sets it.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsEmptyAfterTheOnlyRowIsRemoved)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(64u, 16u));
    const uint32_t only = scene.AddInstance(MakeBoundsRow({5, 0, 0}, 1.0f));
    ASSERT_EQ(ReadWorldBounds(scene).Box, (Mathematics::AABB{{4, -1, -1}, {6, 1, 1}}));
    scene.RemoveInstance(only);
    EXPECT_TRUE(ReadWorldBounds(scene).Box.IsEmpty()) << "the only row was removed";
    scene.AddInstance(MakeBoundsRow({-5, 0, 0}, 1.0f));
    EXPECT_EQ(ReadWorldBounds(scene).Box, (Mathematics::AABB{{-6, -1, -1}, {-4, 1, 1}}))
        << "a row was added to an empty scene";
    scene.Shutdown();
}

// An integer in [low, high], so that random boxes often share a face.
int32_t RandomInteger(std::mt19937& random, int32_t low, int32_t high)
{
    return low + static_cast<int32_t>(random() % static_cast<uint32_t>(high - low + 1));
}

// A row with a random bounding sphere in a sector near the origin; one row in eight has no
// bounds (radius 0).
GPUInstance MakeRandomBoundsRow(std::mt19937& random)
{
    GPUInstance instance = MakeRow(0u);
    instance.boundingCenter.x = static_cast<float>(RandomInteger(random, -20, 20));
    instance.boundingCenter.y = static_cast<float>(RandomInteger(random, -20, 20));
    instance.boundingCenter.z = static_cast<float>(RandomInteger(random, -20, 20));
    instance.boundingRadius = RandomInteger(random, 0, 7) == 0 ? 0.0f : 0.5f * static_cast<float>(RandomInteger(random, 1, 8));
    const int32_t sectorX = RandomInteger(random, -1, 1);
    const int32_t sectorY = RandomInteger(random, -1, 1);
    const int32_t sectorZ = RandomInteger(random, -1, 1);
    PackSector(sectorX, sectorY, sectorZ, instance.sectorPacked[0], instance.sectorPacked[1]);
    return instance;
}

// The union of the live rows' world boxes, built from the bounding spheres alone.
Mathematics::AABB BruteForceWorldBounds(const std::vector<std::optional<GPUInstance>>& rows)
{
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (const std::optional<GPUInstance>& row : rows)
    {
        if (!row || row->boundingRadius <= 0.0f)
            continue;
        const Vector3 center =
            SectorLocalPointRelativeTo(row->boundingCenter, row->sectorPacked[0], row->sectorPacked[1], {0, 0, 0});
        const float radius = row->boundingRadius;
        box.Expand(Vector3{center.x - radius, center.y - radius, center.z - radius});
        box.Expand(Vector3{center.x + radius, center.y + radius, center.z + radius});
    }
    return box;
}

// A seeded sequence of adds, moves, removals, material and transform changes, single and
// batched: after every step the scene's world box equals the union of the live rows' boxes.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsEqualTheUnionOfLiveRowsThroughRandomChanges)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(1024u, 16u));
    std::mt19937 random(1123u);
    std::vector<std::optional<GPUInstance>> rows;
    std::vector<uint32_t> live;
    for (int step = 0; step < 800; ++step)
    {
        live.clear();
        for (uint32_t i = 0; i < rows.size(); ++i)
            if (rows[i])
                live.push_back(i);
        std::shuffle(live.begin(), live.end(), random);
        const uint32_t action = live.size() < 4u ? 0u : random() % 6u;
        if (action <= 1u)
        {
            const GPUInstance row = MakeRandomBoundsRow(random);
            const uint32_t index = scene.AddInstance(row);
            rows.resize(std::max<size_t>(rows.size(), index + 1u));
            rows[index] = row;
        }
        else if (action == 2u)
        {
            scene.RemoveInstance(live[0]);
            rows[live[0]].reset();
        }
        else
        {
            // Action 3 rewrites one row through UpdateInstance, the others up to four rows in one
            // batch. Each rewrite is a move, or a material and transform change only.
            const uint32_t rewriteCount = action == 3u ? 1u : 1u + random() % 4u;
            std::vector<GPUScene::InstanceWrite> writes;
            for (uint32_t i = 0; i < rewriteCount; ++i)
            {
                GPUInstance row = *rows[live[i]];
                if (random() % 2u == 0u)
                    row = MakeRandomBoundsRow(random);
                row.materialIndex = 1u + random() % 4u;
                row.transform = Matrix4x4::Translation({static_cast<float>(step), 0.0f, 0.0f});
                writes.push_back({live[i], row});
                rows[live[i]] = row;
            }
            if (action == 3u)
                scene.UpdateInstance(writes[0].InstanceIndex, writes[0].Instance);
            else
                scene.UpdateInstances(writes, RunRangesConcurrentlyInReverse);
        }
        ASSERT_EQ(ReadWorldBounds(scene).Box, BruteForceWorldBounds(rows)) << "step " << step;
    }
    scene.Shutdown();
}

} // namespace
