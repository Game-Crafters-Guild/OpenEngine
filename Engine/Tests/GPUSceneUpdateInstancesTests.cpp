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
#include "Memory/AllocationCountScope.h"
#include "Types/FunctionRef.h"

#include "EngineLogCapture.h"
#include "GITraceSceneTestAccess.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <optional>
#include <random>
#include <span>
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
        m_Device = MakeHeadlessDevice();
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

// The scene's world box from one read; empty when the scene reports no box.
Mathematics::AABB ReadWorldBounds(const GPUScene& scene)
{
    Mathematics::AABB box = Mathematics::AABB::Empty();
    if (!scene.GetInstancesWorldBounds(box.min, box.max))
        box = Mathematics::AABB::Empty();
    return box;
}

// The block rebuilds that keeping the world box made since `mark`; moves `mark` to now.
uint64_t TakeBlockRebuilds(const GPUScene& scene, uint64_t& mark)
{
    const uint64_t now = scene.GetInstanceBoundsWork().BlockRebuilds;
    const uint64_t taken = now - mark;
    mark = now;
    return taken;
}

// Runs the ranges as one range on this thread.
void RunRangesInOrder(size_t count, FunctionRef<void(size_t, size_t)> body)
{
    body(0, count);
}

// Rows on the six faces of the box [-11, 11]^3 and one row inside it, all in one block. Only a
// rewrite or a removal that takes a row off a face of the box makes the block read its rows again.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsReadABlockOnlyWhenARowLeavesAFaceOfTheBox)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(64u, 16u));
    const Vector3 faceCenters[] = {{-10, 0, 0}, {10, 0, 0}, {0, -10, 0}, {0, 10, 0}, {0, 0, -10}, {0, 0, 10}};
    for (const Vector3& center : faceCenters)
        scene.AddInstance(MakeBoundsRow(center, 1.0f));
    const uint32_t inside = scene.AddInstance(MakeBoundsRow({0, 0, 0}, 1.0f));
    ASSERT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11, 11, 11}}));
    uint64_t mark = scene.GetInstanceBoundsWork().BlockRebuilds;

    scene.UpdateInstance(inside, MakeBoundsRow({2, 3, 1}, 1.0f));
    EXPECT_EQ(TakeBlockRebuilds(scene, mark), 0u) << "a row inside the box moved inside it";
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11, 11, 11}}));

    GPUInstance minFaceRow = MakeBoundsRow(faceCenters[0], 1.0f);
    minFaceRow.materialIndex = 3u;
    scene.UpdateInstance(0u, minFaceRow);
    EXPECT_EQ(TakeBlockRebuilds(scene, mark), 0u) << "a row on a face changed only its material";

    const uint32_t added = scene.AddInstance(MakeBoundsRow({0, 0, 20}, 1.0f));
    EXPECT_EQ(TakeBlockRebuilds(scene, mark), 0u) << "a row was added";
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11, 11, 21}}));

    GPUScene::InstanceWrite insideMove{inside, MakeBoundsRow({-3, 0, 0}, 1.0f)};
    GPUScene::InstanceWrite maxFaceTransform{1u, MakeBoundsRow(faceCenters[1], 1.0f)};
    maxFaceTransform.Instance.transform = Matrix4x4::Translation({0.0f, 4.0f, 0.0f});
    const GPUScene::InstanceWrite batch[] = {insideMove, maxFaceTransform};
    scene.UpdateInstances(batch, RunRangesConcurrentlyInReverse);
    EXPECT_EQ(TakeBlockRebuilds(scene, mark), 0u) << "a batch moved an inside row and changed a face row's transform";

    scene.UpdateInstance(added, MakeBoundsRow({0, 0, 0}, 1.0f));
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11, 11, 11}}));
    EXPECT_EQ(TakeBlockRebuilds(scene, mark), 1u) << "the row on the max z face moved inward";

    scene.RemoveInstance(0u);
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-4, -11, -11}, {11, 11, 11}}));
    EXPECT_EQ(TakeBlockRebuilds(scene, mark), 1u) << "the row on the min x face was removed";

    const GPUScene::InstanceWrite maxFaceMove[] = {{1u, MakeBoundsRow({0, 0, 0}, 1.0f)}};
    scene.UpdateInstances(maxFaceMove, RunRangesConcurrentlyInReverse);
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-4, -11, -11}, {1, 11, 11}}));
    EXPECT_EQ(TakeBlockRebuilds(scene, mark), 1u) << "a batch moved the row on the max x face inward";
    scene.Shutdown();
}

// A row moves out past the max x face of the box [-11, 11]^3 and back in, in one frame. The box
// keeps no part of the outward box at the next read.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsStayExactWhenARowMovesOutAndBackBetweenTwoReads)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(64u, 16u));
    const Vector3 faceCenters[] = {{-10, 0, 0}, {10, 0, 0}, {0, -10, 0}, {0, 10, 0}, {0, 0, -10}, {0, 0, 10}};
    for (const Vector3& center : faceCenters)
        scene.AddInstance(MakeBoundsRow(center, 1.0f));
    const uint32_t mover = scene.AddInstance(MakeBoundsRow({0, 0, 0}, 1.0f));
    ASSERT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11, 11, 11}}));

    scene.UpdateInstance(mover, MakeBoundsRow({20, 0, 0}, 1.0f));
    scene.UpdateInstance(mover, MakeBoundsRow({10.5f, 0, 0}, 1.0f));
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11.5f, 11, 11}}));
    EXPECT_EQ(ReadWorldBounds(scene), GPUSceneTestAccess::RescanWorldBounds(scene));
    scene.Shutdown();
}

// The row on the max z face of the box [-11, 11]^3 moves outward, slides along the face and grows.
// It keeps the face each time, so no row is read and the box follows it.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsReadNoRowWhenARowKeepsItsFace)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(64u, 16u));
    const Vector3 faceCenters[] = {{-10, 0, 0}, {10, 0, 0}, {0, -10, 0}, {0, 10, 0}, {0, 0, -10}, {0, 0, 10}};
    for (const Vector3& center : faceCenters)
        scene.AddInstance(MakeBoundsRow(center, 1.0f));
    scene.AddInstance(MakeBoundsRow({0, 0, 0}, 1.0f));
    constexpr uint32_t kMaxZRow = 5u;
    const uint64_t rowsBefore = scene.GetInstanceBoundsWork().RowsRead;

    scene.UpdateInstance(kMaxZRow, MakeBoundsRow({0, 0, 12}, 1.0f));
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11, 11, 13}}));
    EXPECT_EQ(scene.GetInstanceBoundsWork().RowsRead - rowsBefore, 0u) << "the row moved outward";
    scene.UpdateInstance(kMaxZRow, MakeBoundsRow({3, 0, 12}, 1.0f));
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11, 11, 13}}));
    EXPECT_EQ(scene.GetInstanceBoundsWork().RowsRead - rowsBefore, 0u) << "the row slid along the face";
    const GPUScene::InstanceWrite grow[] = {{kMaxZRow, MakeBoundsRow({3, 0, 12}, 2.0f)}};
    scene.UpdateInstances(grow, RunRangesConcurrentlyInReverse);
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-11, -11, -11}, {11, 11, 14}}));
    EXPECT_EQ(scene.GetInstanceBoundsWork().RowsRead - rowsBefore, 0u) << "a batch made the row larger";
    EXPECT_EQ(ReadWorldBounds(scene), GPUSceneTestAccess::RescanWorldBounds(scene));
    scene.Shutdown();
}

// The removal of the only row empties the box, and the next added row alone sets it.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsEmptyAfterTheOnlyRowIsRemoved)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(64u, 16u));
    const uint32_t only = scene.AddInstance(MakeBoundsRow({5, 0, 0}, 1.0f));
    ASSERT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{4, -1, -1}, {6, 1, 1}}));
    scene.RemoveInstance(only);
    EXPECT_TRUE(ReadWorldBounds(scene).IsEmpty()) << "the only row was removed";
    scene.AddInstance(MakeBoundsRow({-5, 0, 0}, 1.0f));
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-6, -1, -1}, {-4, 1, 1}}))
        << "a row was added to an empty scene";
    scene.Shutdown();
}

// A NaN radius gives a box that no union takes; an infinite radius gives an infinite box. The
// world box keeps both rules, also when such a row moves away or is removed.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsSkipANaNSphereAndTakeAnInfiniteOne)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(64u, 16u));
    scene.AddInstance(MakeBoundsRow({0, 0, 0}, 1.0f));
    const uint32_t notANumber = scene.AddInstance(MakeBoundsRow({0, 0, 0}, std::numeric_limits<float>::quiet_NaN()));
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-1, -1, -1}, {1, 1, 1}})) << "a NaN radius was added";
    const uint32_t infinite = scene.AddInstance(MakeBoundsRow({3, 0, 0}, std::numeric_limits<float>::infinity()));
    const Mathematics::AABB everything = ReadWorldBounds(scene);
    EXPECT_EQ(everything.max.x, std::numeric_limits<float>::infinity()) << "an infinite radius was added";
    EXPECT_EQ(everything, GPUSceneTestAccess::RescanWorldBounds(scene));
    scene.UpdateInstance(infinite, MakeBoundsRow({3, 0, 0}, 1.0f));
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-1, -1, -1}, {4, 1, 1}})) << "the infinite radius became 1";
    scene.UpdateInstance(notANumber, MakeBoundsRow({0, 9, 0}, 1.0f));
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-1, -1, -1}, {4, 10, 1}})) << "the NaN radius became 1";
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

// The world box of one row, built from its bounding sphere alone; empty for a row with no bounds.
Mathematics::AABB RowWorldBox(const GPUInstance& row)
{
    if (row.boundingRadius <= 0.0f)
        return Mathematics::AABB::Empty();
    const Vector3 center =
        SectorLocalPointRelativeTo(row.boundingCenter, row.sectorPacked[0], row.sectorPacked[1], {0, 0, 0});
    const float radius = row.boundingRadius;
    return {{center.x - radius, center.y - radius, center.z - radius},
            {center.x + radius, center.y + radius, center.z + radius}};
}

// The union of the live rows' world boxes.
Mathematics::AABB BruteForceWorldBounds(const std::vector<std::optional<GPUInstance>>& rows)
{
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (const std::optional<GPUInstance>& row : rows)
        if (row)
            box.Expand(RowWorldBox(*row));
    return box;
}

// A model of the full-rescan rule: one cached box, and each row of a call is compared with the box as of the call.
// A row whose old box touched a face makes the next read scan every row and make the box exact; else the
// call widens the box.
class FullRescanBoundsModel
{
  public:
    void Note(const GPUInstance& oldRow, const GPUInstance& newRow)
    {
        const Mathematics::AABB oldBox = RowWorldBox(oldRow);
        const Mathematics::AABB newBox = RowWorldBox(newRow);
        if (m_ScanAll || oldBox == newBox)
            return;
        const Mathematics::AABB& box = m_Box;
        if (!oldBox.IsEmpty() &&
            (oldBox.min.x <= box.min.x || oldBox.min.y <= box.min.y || oldBox.min.z <= box.min.z ||
             oldBox.max.x >= box.max.x || oldBox.max.y >= box.max.y || oldBox.max.z >= box.max.z))
            m_CallScans = true;
        else
            m_CallAdded.Expand(newBox);
    }
    // Ends a mutator call: applies the rows noted since the last call.
    void EndCall()
    {
        if (m_CallScans)
            m_ScanAll = true;
        else if (!m_ScanAll)
            m_Box.Expand(m_CallAdded);
        m_CallScans = false;
        m_CallAdded = Mathematics::AABB::Empty();
    }
    void ScanAllAtNextRead() { m_ScanAll = true; }
    // The rows that a read of the box scans now. The cached box becomes `box`.
    uint64_t Read(const Mathematics::AABB& box, size_t tableRows)
    {
        const uint64_t rows = m_ScanAll ? tableRows : 0u;
        m_ScanAll = false;
        m_Box = box;
        return rows;
    }

  private:
    Mathematics::AABB m_Box = Mathematics::AABB::Empty();
    Mathematics::AABB m_CallAdded = Mathematics::AABB::Empty();
    bool m_CallScans = false;
    bool m_ScanAll = true;
};

// The rows of a scene as a test keeps them: index i holds row i, empty for a free slot. Each change
// also goes to a model of the full-rescan rule.
class ModeledBoundsScene
{
  public:
    explicit ModeledBoundsScene(GPUScene& scene) : m_Scene(scene) {}

    const std::vector<std::optional<GPUInstance>>& Rows() const { return m_Rows; }

    // The rows that the full-rescan rule reads at a read of the box now.
    uint64_t TakeFullRescanRowsRead() { return m_FullRescanRule.Read(BruteForceWorldBounds(m_Rows), m_Rows.size()); }

    // The live row indices in random order.
    const std::vector<uint32_t>& ShuffledLive(std::mt19937& random)
    {
        m_Live.clear();
        for (uint32_t i = 0; i < m_Rows.size(); ++i)
            if (m_Rows[i])
                m_Live.push_back(i);
        std::shuffle(m_Live.begin(), m_Live.end(), random);
        return m_Live;
    }

    void Add(const GPUInstance& row)
    {
        const uint32_t index = m_Scene.AddInstance(row);
        m_Rows.resize(std::max<size_t>(m_Rows.size(), index + 1u));
        m_Rows[index] = row;
        m_FullRescanRule.Note(MakeBoundsRow({0, 0, 0}, 0.0f), row);
        m_FullRescanRule.EndCall();
    }

    // Removes the rows with one RemoveInstances call, or with one RemoveInstance call for each row.
    void Remove(std::span<const uint32_t> indices, bool callForEachRow)
    {
        if (!callForEachRow)
            m_Scene.RemoveInstances(indices);
        for (const uint32_t index : indices)
        {
            if (callForEachRow)
                m_Scene.RemoveInstance(index);
            m_FullRescanRule.Note(*m_Rows[index], MakeBoundsRow({0, 0, 0}, 0.0f));
            m_Rows[index].reset();
            if (callForEachRow)
                m_FullRescanRule.EndCall();
        }
        m_FullRescanRule.EndCall();
        while (!m_Rows.empty() && !m_Rows.back())
            m_Rows.pop_back();
    }

    // Writes the rows with one UpdateInstances call that runs its ranges with `runRanges`, or with one
    // UpdateInstance call for each row when `runRanges` is null.
    void Rewrite(std::span<const GPUScene::InstanceWrite> writes, GPUScene::RangeRunner* runRanges)
    {
        if (runRanges != nullptr)
            m_Scene.UpdateInstances(writes, *runRanges);
        for (const GPUScene::InstanceWrite& write : writes)
        {
            if (runRanges == nullptr)
                m_Scene.UpdateInstance(write.InstanceIndex, write.Instance);
            m_FullRescanRule.Note(*m_Rows[write.InstanceIndex], write.Instance);
            m_Rows[write.InstanceIndex] = write.Instance;
            if (runRanges == nullptr)
                m_FullRescanRule.EndCall();
        }
        m_FullRescanRule.EndCall();
    }

    // Adds random rows until the scene's row capacity grows, then removes the added rows.
    void GrowCapacityAndShrinkBack(std::mt19937& random)
    {
        const size_t capacity = GPUSceneTestAccess::InstanceRowCapacity(m_Scene);
        const size_t rowsBefore = m_Rows.size();
        while (GPUSceneTestAccess::InstanceRowCapacity(m_Scene) == capacity)
            Add(MakeRandomBoundsRow(random));
        std::vector<uint32_t> added;
        for (size_t index = rowsBefore; index < m_Rows.size(); ++index)
            added.push_back(static_cast<uint32_t>(index));
        Remove(added, false);
    }

    // Shuts the scene down and initializes it again with no rows.
    void Reinitialize(uint32_t instanceRowLimit)
    {
        m_Scene.Shutdown();
        ASSERT_TRUE(m_Scene.Initialize(instanceRowLimit, 16u));
        m_Rows.clear();
        m_FullRescanRule.ScanAllAtNextRead();
    }

  private:
    GPUScene& m_Scene;
    std::vector<std::optional<GPUInstance>> m_Rows;
    std::vector<uint32_t> m_Live;
    FullRescanBoundsModel m_FullRescanRule;
};

// Reads the box once. The box equals two full reads, and the rows read since `rowsReadMark` are at most
// those that the full-rescan rule reads; moves `rowsReadMark` to now.
void ExpectAnExactReadWithinTheFullRescanRule(const GPUScene& scene, ModeledBoundsScene& rows, uint64_t& rowsReadMark)
{
    const Mathematics::AABB box = ReadWorldBounds(scene);
    EXPECT_EQ(box, BruteForceWorldBounds(rows.Rows()));
    EXPECT_EQ(box, GPUSceneTestAccess::RescanWorldBounds(scene));
    const uint64_t rowsRead = scene.GetInstanceBoundsWork().RowsRead - rowsReadMark;
    rowsReadMark += rowsRead;
    EXPECT_LE(rowsRead, rows.TakeFullRescanRowsRead());
}

void AddRandomRows(ModeledBoundsScene& rows, std::mt19937& random, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        rows.Add(MakeRandomBoundsRow(random));
}

// Rewrites of the rows `indices`: each is a move, or a material and transform change only.
std::vector<GPUScene::InstanceWrite> MakeRandomRewrites(const ModeledBoundsScene& rows, std::span<const uint32_t> indices,
                                                        std::mt19937& random, int frame)
{
    std::vector<GPUScene::InstanceWrite> writes;
    for (const uint32_t index : indices)
    {
        GPUInstance row = *rows.Rows()[index];
        if (random() % 2u == 0u)
            row = MakeRandomBoundsRow(random);
        row.materialIndex = 1u + random() % 4u;
        row.transform = Matrix4x4::Translation({static_cast<float>(frame), 0.0f, 0.0f});
        writes.push_back({index, row});
    }
    return writes;
}

// One random mutator call: adds; removals of a few rows (one call or one for each row), of a block, or of
// the last rows; single and batched rewrites; and a batch on one range in random row order, so that most
// rows start a stage entry and the stage flushes.
void MakeRandomBoundsCall(ModeledBoundsScene& rows, std::mt19937& random, int frame)
{
    constexpr uint32_t kBlockRows = InstanceBoundsBlocks::kBlockRows;
    GPUScene::RangeRunner concurrentRanges(RunRangesConcurrentlyInReverse);
    GPUScene::RangeRunner oneRange(RunRangesInOrder);
    const std::vector<uint32_t>& live = rows.ShuffledLive(random);
    const uint32_t action = live.size() < 2u * kBlockRows ? 0u : random() % 8u;
    if (action <= 1u)
    {
        AddRandomRows(rows, random, 1u + random() % 40u);
    }
    else if (action == 2u)
    {
        rows.Remove(std::span(live).first(1u + random() % 6u), random() % 2u == 0u);
    }
    else if (action == 3u)
    {
        const uint32_t block = live[0] / kBlockRows;
        std::vector<uint32_t> blockRows;
        for (const uint32_t index : live)
            if (index / kBlockRows == block)
                blockRows.push_back(index);
        rows.Remove(blockRows, false);
    }
    else if (action == 4u)
    {
        std::vector<uint32_t> last(live.begin(), live.end());
        std::sort(last.begin(), last.end());
        const size_t keep = last.size() - std::min<size_t>(last.size(), 1u + random() % 40u);
        last.erase(last.begin(), last.begin() + static_cast<std::ptrdiff_t>(keep));
        rows.Remove(last, false);
    }
    else if (action == 5u)
    {
        rows.Rewrite(MakeRandomRewrites(rows, std::span(live).first(1u), random, frame), nullptr);
    }
    else if (action == 6u)
    {
        rows.Rewrite(MakeRandomRewrites(rows, std::span(live).first(1u + random() % 40u), random, frame),
                     &concurrentRanges);
    }
    else
    {
        const size_t count = std::min<size_t>(live.size(), 100u + random() % 31u);
        rows.Rewrite(MakeRandomRewrites(rows, std::span(live).first(count), random, frame), &oneRange);
    }
}

// Seeded frames of zero to five random calls and one read; one frame grows the row capacity, and one
// shuts the scene down and initializes it again. At every read the box equals two full reads, and the
// rows read since the last read are at most those that the full-rescan rule reads.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsEqualTheUnionOfLiveRowsThroughRandomChanges)
{
    constexpr uint32_t kBlockRows = InstanceBoundsBlocks::kBlockRows;
    constexpr uint32_t kInstanceRowLimit = 1u << 16u;
    constexpr int kFrames = 600;
    constexpr int kGrowCapacityFrame = 200;
    constexpr int kReinitializeFrame = 400;
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(kInstanceRowLimit, 16u));
    std::mt19937 random(1123u);
    ModeledBoundsScene rows(scene);
    AddRandomRows(rows, random, 6u * kBlockRows);
    ReadWorldBounds(scene);
    rows.TakeFullRescanRowsRead();
    const InstanceBoundsBlocks::Work before = scene.GetInstanceBoundsWork();
    uint64_t rowsReadMark = before.RowsRead;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        if (frame == kGrowCapacityFrame)
            rows.GrowCapacityAndShrinkBack(random);
        if (frame == kReinitializeFrame)
        {
            rows.Reinitialize(kInstanceRowLimit);
            ASSERT_FALSE(HasFatalFailure());
            AddRandomRows(rows, random, 3u * kBlockRows + random() % kBlockRows);
        }
        const uint32_t calls = random() % 6u;
        for (uint32_t call = 0; call < calls; ++call)
            MakeRandomBoundsCall(rows, random, frame);
        SCOPED_TRACE(::testing::Message() << "frame " << frame << ", calls " << calls);
        ExpectAnExactReadWithinTheFullRescanRule(scene, rows, rowsReadMark);
        ASSERT_FALSE(HasFailure());
    }
    // The sequence exercises every path: blocks that read their rows and unions of the blocks.
    const InstanceBoundsBlocks::Work after = scene.GetInstanceBoundsWork();
    EXPECT_GT(after.BlockRebuilds - before.BlockRebuilds, 0u);
    EXPECT_GT(after.UnionRebuilds - before.UnionRebuilds, 0u);
    scene.Shutdown();
}

// 100 rows in one block; the rows 0 to 3 hold the min x face in turn. In one frame two RemoveInstance
// calls take rows 0 and 1, and in the next two UpdateInstance calls move rows 2 and 3 inward. Each read
// of the box reads no more rows than the full-rescan rule, which reads every row once at the read.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsReadNoMoreRowsThanAFullRescanWhenSingleCallsTakeTheFaceRows)
{
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(4096u, 16u));
    ModeledBoundsScene rows(scene);
    std::mt19937 random(7u);
    std::uniform_real_distribution<float> across(-50.0f, 50.0f);
    for (uint32_t i = 0; i < 100u; ++i)
        rows.Add(MakeBoundsRow({10.0f + static_cast<float>(i), across(random), across(random)}, 1.0f));
    ReadWorldBounds(scene);
    rows.TakeFullRescanRowsRead();
    uint64_t rowsReadMark = scene.GetInstanceBoundsWork().RowsRead;

    const uint32_t removed[] = {0u, 1u};
    rows.Remove(removed, true);
    ExpectAnExactReadWithinTheFullRescanRule(scene, rows, rowsReadMark);

    std::vector<GPUScene::InstanceWrite> moves;
    for (const uint32_t index : {2u, 3u})
    {
        GPUInstance moved = *rows.Rows()[index];
        moved.boundingCenter.x = 60.0f;
        moves.push_back({index, moved});
    }
    rows.Rewrite(moves, nullptr);
    ExpectAnExactReadWithinTheFullRescanRule(scene, rows, rowsReadMark);
    scene.Shutdown();
}

// 76,800 rows of radius 1 on flat ground, over 2 km: every row holds the min y face. In one frame a cell
// of 1,000 rows lifts 0.5 m with one UpdateInstance call for each row, and in the next another cell leaves
// with one RemoveInstance call for each row. Each read reads no more rows than the full-rescan rule.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsReadNoMoreRowsThanAFullRescanWhenACellOnTheGroundChangesRowByRow)
{
    constexpr uint32_t kRows = 600u * InstanceBoundsBlocks::kBlockRows;
    constexpr uint32_t kCellRows = 1000u;
    constexpr uint32_t kLiftedCell = 38400u;
    constexpr uint32_t kRemovedCell = 10000u;
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(1u << 17u, 16u));
    ModeledBoundsScene rows(scene);
    std::mt19937 random(9924u);
    std::uniform_real_distribution<float> across(-1000.0f, 1000.0f);
    for (uint32_t i = 0; i < kRows; ++i)
        rows.Add(MakeBoundsRow({across(random), 1.0f, across(random)}, 1.0f));
    ReadWorldBounds(scene);
    rows.TakeFullRescanRowsRead();
    uint64_t rowsReadMark = scene.GetInstanceBoundsWork().RowsRead;

    std::vector<GPUScene::InstanceWrite> lifts;
    for (uint32_t index = kLiftedCell; index < kLiftedCell + kCellRows; ++index)
    {
        GPUInstance lifted = *rows.Rows()[index];
        lifted.boundingCenter.y += 0.5f;
        lifts.push_back({index, lifted});
    }
    rows.Rewrite(lifts, nullptr);
    ExpectAnExactReadWithinTheFullRescanRule(scene, rows, rowsReadMark);

    std::vector<uint32_t> removed;
    for (uint32_t index = kRemovedCell; index < kRemovedCell + kCellRows; ++index)
        removed.push_back(index);
    rows.Remove(removed, true);
    ExpectAnExactReadWithinTheFullRescanRule(scene, rows, rowsReadMark);
    scene.Shutdown();
}

// 600 blocks. Row 0 of block k lies at x = 2000 - k, and the other rows lie in [0, 100]. In one frame the
// row 0 of each block moves inward with its own call, block 0's row last: it held the max x face. Every
// block is then stale, and the read takes the union of the blocks once.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsTakeOneUnionAtAReadWhenEveryBlockIsStale)
{
    constexpr uint32_t kBlockRows = InstanceBoundsBlocks::kBlockRows;
    constexpr uint32_t kBlocks = 600u;
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(1u << 17u, 16u));
    ModeledBoundsScene rows(scene);
    std::mt19937 random(5u);
    std::uniform_real_distribution<float> inside(0.0f, 100.0f);
    for (uint32_t i = 0; i < kBlocks * kBlockRows; ++i)
    {
        const float x = i % kBlockRows == 0u ? 2000.0f - static_cast<float>(i / kBlockRows) : inside(random);
        rows.Add(MakeBoundsRow({x, inside(random), inside(random)}, 1.0f));
    }
    ReadWorldBounds(scene);
    rows.TakeFullRescanRowsRead();
    const InstanceBoundsBlocks::Work before = scene.GetInstanceBoundsWork();
    uint64_t rowsReadMark = before.RowsRead;

    for (uint32_t step = 1u; step <= kBlocks; ++step)
    {
        const uint32_t index = (step % kBlocks) * kBlockRows;
        GPUInstance moved = *rows.Rows()[index];
        moved.boundingCenter.x = 50.0f;
        const GPUScene::InstanceWrite write[] = {{index, moved}};
        rows.Rewrite(write, nullptr);
    }
    ExpectAnExactReadWithinTheFullRescanRule(scene, rows, rowsReadMark);
    EXPECT_EQ(scene.GetInstanceBoundsWork().UnionRebuilds - before.UnionRebuilds, 1u);
    scene.Shutdown();
}

// A field of 20 blocks of still rows. One row in the middle of the field holds the top face and
// moves up and down for 600 updates, as a creature that flies over a scene. The box follows it
// exactly, and no update reads every row: an update reads at most the mover's block.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsReadOneBlockWhenTheRowOnAFaceMoves)
{
    constexpr uint32_t kBlockRows = InstanceBoundsBlocks::kBlockRows;
    constexpr uint32_t kRows = 20u * kBlockRows;
    constexpr uint32_t kMover = 7u * kBlockRows + kBlockRows / 2u;
    constexpr uint32_t kUpdates = 600u;
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(4096u, 16u));
    for (uint32_t i = 0; i < kRows; ++i)
        scene.AddInstance(MakeBoundsRow({static_cast<float>(i % 64u), 0.0f, static_cast<float>(i / 64u)}, 1.0f));

    const InstanceBoundsBlocks::Work before = scene.GetInstanceBoundsWork();
    uint32_t updatesThatReadEveryRow = 0;
    uint64_t mostRowsInOneUpdate = 0;
    for (uint32_t update = 0; update < kUpdates; ++update)
    {
        const float height = 40.0f + static_cast<float>(update % 7u);
        const GPUScene::InstanceWrite write[] = {{kMover, MakeBoundsRow({10.0f, height, 20.0f}, 1.0f)}};
        const uint64_t rowsBefore = scene.GetInstanceBoundsWork().RowsRead;
        scene.UpdateInstances(write, RunRangesInOrder);
        ASSERT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-1, -1, -1}, {64, height + 1.0f, 40}}))
            << "update " << update;
        const uint64_t rowsRead = scene.GetInstanceBoundsWork().RowsRead - rowsBefore;
        mostRowsInOneUpdate = std::max(mostRowsInOneUpdate, rowsRead);
        updatesThatReadEveryRow += rowsRead >= kRows ? 1u : 0u;
    }
    const InstanceBoundsBlocks::Work after = scene.GetInstanceBoundsWork();
    EXPECT_EQ(updatesThatReadEveryRow, 0u);
    EXPECT_LE(mostRowsInOneUpdate, kBlockRows);
    EXPECT_LE(after.UnionRebuilds - before.UnionRebuilds, kUpdates);
    scene.Shutdown();
}

// 40 blocks of rows scattered over 1 km, and 200 movers among them that stay at least 4 m inside
// every face of the box. Movers often hold a face of their own block, but no row holds a face of
// the box, so no update reads a row, as with the full-rescan rule. The box follows the movers exactly.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsReadNoRowWhenTheMoversStayInsideTheBox)
{
    constexpr uint32_t kRows = 40u * InstanceBoundsBlocks::kBlockRows;
    constexpr uint32_t kMovers = 200u;
    constexpr uint32_t kUpdates = 120u;
    constexpr float kOrbit = 3.0f;
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(8192u, 16u));
    std::mt19937 random(9924u);
    std::uniform_real_distribution<float> across(-500.0f, 500.0f);
    std::uniform_real_distribution<float> height(0.0f, 40.0f);
    std::uniform_real_distribution<float> radius(0.5f, 6.0f);
    std::vector<GPUInstance> rows(kRows);
    for (GPUInstance& row : rows)
    {
        row = MakeBoundsRow({across(random), height(random), across(random)}, radius(random));
        scene.AddInstance(row);
    }
    // Movers circle with a radius of kOrbit about a point kOrbit away, so they move at most
    // 2 kOrbit = 6 m from where they start, which is at least 10 m inside every face.
    const Mathematics::AABB box = ReadWorldBounds(scene);
    std::vector<uint32_t> order(kRows);
    for (uint32_t i = 0; i < kRows; ++i)
        order[i] = i;
    std::shuffle(order.begin(), order.end(), random);
    std::vector<uint32_t> movers;
    for (uint32_t i = 0; i < kRows && movers.size() < kMovers; ++i)
    {
        const Mathematics::AABB start = RowWorldBox(rows[order[i]]);
        if (start.min.x > box.min.x + 10.0f && start.min.y > box.min.y + 10.0f && start.min.z > box.min.z + 10.0f &&
            start.max.x < box.max.x - 10.0f && start.max.y < box.max.y - 10.0f && start.max.z < box.max.z - 10.0f)
            movers.push_back(order[i]);
    }
    ASSERT_EQ(movers.size(), kMovers);
    std::vector<Vector3> pivots;
    for (const uint32_t mover : movers)
        pivots.push_back(rows[mover].boundingCenter - Vector3{kOrbit, 0.0f, 0.0f});

    std::vector<GPUScene::InstanceWrite> writes(kMovers);
    const InstanceBoundsBlocks::Work before = scene.GetInstanceBoundsWork();
    for (uint32_t update = 1u; update <= kUpdates; ++update)
    {
        for (uint32_t m = 0; m < kMovers; ++m)
        {
            const float angle = 0.1f * static_cast<float>(update) + static_cast<float>(m);
            GPUInstance& row = rows[movers[m]];
            row.boundingCenter = pivots[m] + Vector3{std::cos(angle) * kOrbit, 0.0f, std::sin(angle) * kOrbit};
            writes[m] = {movers[m], row};
        }
        scene.UpdateInstances(writes, RunRangesConcurrentlyInReverse);
        ASSERT_EQ(ReadWorldBounds(scene), GPUSceneTestAccess::RescanWorldBounds(scene)) << "update " << update;
    }
    const InstanceBoundsBlocks::Work after = scene.GetInstanceBoundsWork();
    EXPECT_EQ(after.RowsRead - before.RowsRead, 0u);
    EXPECT_EQ(after.BlockRebuilds - before.BlockRebuilds, 0u);
    scene.Shutdown();
}

// One range of 130 writes alternates between two blocks, so the stage flushes twice. The first writes
// lift rows highest and take the row off the max x face; the last writes leave no face, so no read
// repairs a lost change. The box keeps every change.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsKeepEveryChangeOfARangeThatFlushesItsStage)
{
    constexpr uint32_t kBlockRows = InstanceBoundsBlocks::kBlockRows;
    constexpr uint32_t kWrites = 130u;
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(4096u, 16u));
    for (uint32_t i = 0; i < 2u * kBlockRows; ++i)
        scene.AddInstance(MakeBoundsRow({static_cast<float>(i), 0.0f, 0.0f}, i % kBlockRows == 0u ? 1.0f : 0.5f));
    ASSERT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-1, -1, -1}, {255.5f, 1, 1}}));

    // Write w takes row 255 - w / 2 of block 1 for odd w, and row 127 - w / 2 of block 0 for even w.
    std::vector<GPUScene::InstanceWrite> writes;
    for (uint32_t w = 0; w < kWrites; ++w)
    {
        const uint32_t row = (w % 2u == 1u ? 2u * kBlockRows : kBlockRows) - 1u - w / 2u;
        const float lift = static_cast<float>(kWrites - w);
        writes.push_back({row, MakeBoundsRow({0.5f * static_cast<float>(row), lift, 0.0f}, 0.5f)});
    }
    scene.UpdateInstances(writes, RunRangesInOrder);
    // The rows of block 1 that stay hold max x (row 190); write 0 lifts row 127 highest.
    EXPECT_EQ(ReadWorldBounds(scene), (Mathematics::AABB{{-1, -1, -1}, {190.5f, 130.5f, 1}}));
    EXPECT_EQ(ReadWorldBounds(scene), GPUSceneTestAccess::RescanWorldBounds(scene));
    scene.Shutdown();
}

// Once warm, keeping the world box asks for no heap memory. A frame moves a row on a face and rows
// inside the box in one batch, moves three other rows on faces with one call each, and reads the box.
TEST_F(GPUSceneUpdateInstancesTest, WorldBoundsAskForNoHeapMemoryInAWarmFrame)
{
    constexpr uint32_t kRows = 4u * InstanceBoundsBlocks::kBlockRows;
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(4096u, 16u));
    for (uint32_t i = 0; i < kRows; ++i)
        scene.AddInstance(MakeBoundsRow({static_cast<float>(i % 32u), 0.0f, static_cast<float>(i / 32u)}, 1.0f));
    std::array<GPUScene::InstanceWrite, 3> writes{};
    const auto moveRows = [&](uint32_t frame)
    {
        const float offset = static_cast<float>(frame % 5u);
        writes[0] = {10u, MakeBoundsRow({5.0f, 30.0f + offset, 3.0f}, 1.0f)};
        writes[1] = {200u, MakeBoundsRow({8.0f + offset, 0.0f, 6.0f}, 1.0f)};
        writes[2] = {300u, MakeBoundsRow({9.0f, 0.0f, 7.0f + offset}, 1.0f)};
        scene.UpdateInstances(writes, RunRangesInOrder);
        scene.UpdateInstance(450u, MakeBoundsRow({-20.0f - offset, 0.0f, 2.0f}, 1.0f));
        scene.UpdateInstance(451u, MakeBoundsRow({4.0f, -10.0f - offset, 5.0f}, 1.0f));
        scene.UpdateInstance(452u, MakeBoundsRow({6.0f, 0.0f, 30.0f + offset}, 1.0f));
        ReadWorldBounds(scene);
    };
    for (uint32_t frame = 0; frame < 8u; ++frame)
        moveRows(frame);

    const InstanceBoundsBlocks::Work before = scene.GetInstanceBoundsWork();
    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    for (uint32_t frame = 8u; frame < 108u; ++frame)
        moveRows(frame);
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_GT(scene.GetInstanceBoundsWork().BlockRebuilds - before.BlockRebuilds, 0u)
        << "the frames move rows on faces, so blocks read their rows";
    scene.Shutdown();
}

// Below the first row capacity, a warm frame in which rows start and stop to read the skin palette asks for no heap memory.
TEST_F(GPUSceneUpdateInstancesTest, SkinnedRowsAskForNoHeapMemoryInAWarmFrame)
{
    constexpr uint32_t kRows = 300u;
    GPUScene scene(m_Device.get());
    ASSERT_TRUE(scene.Initialize(4096u, 16u));
    for (uint32_t i = 0; i < kRows; ++i)
        scene.AddInstance(MakeBoundsRow({static_cast<float>(i), 0.0f, 0.0f}, 1.0f));
    const auto setPalettes = [&scene](uint32_t offset)
    {
        for (uint32_t i = 0; i < kRows; ++i)
        {
            GPUInstance row = MakeBoundsRow({static_cast<float>(i), 1.0f, 0.0f}, 1.0f);
            row.skinPaletteOffset = offset;
            scene.UpdateInstance(i, row);
        }
    };
    setPalettes(0u);
    ASSERT_TRUE(scene.GetSkinnedRows().empty()) << "premise: the warm frame read no skin palette";

    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    setPalettes(64u);
    const size_t skinned = scene.GetSkinnedRows().size();
    setPalettes(0u);
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_EQ(skinned, kRows);
    EXPECT_TRUE(scene.GetSkinnedRows().empty());
    scene.Shutdown();
}

// Changed-slot log stays disabled with zero writes until enabled, records single and spilled (>256)
// parallel UpdateInstances ranges once enabled, and resets cleanly on Shutdown.
TEST_F(GPUSceneUpdateInstancesTest, ChangedSlotLogIsLazyAndHandlesSingleAndSpilledParallelBatches)
{
    constexpr uint32_t kRowCount = 1600u;
    auto scene = MakeConvergedScene(kRowCount);
    EXPECT_FALSE(scene->IsChangedSlotLogEnabled());
    EXPECT_EQ(scene->GetChangedInstanceSlotCount(), 0u);

    std::vector<uint32_t> readSlots;
    EXPECT_FALSE(scene->ReadChangedInstanceSlotsSince(0u, readSlots));

    // Mutating rows while disabled records nothing across single and parallel batched paths.
    scene->UpdateInstance(0u, MakeRow(50u));
    scene->BumpInstanceContinuityStamp(1u);
    std::vector<GPUScene::InstanceWrite> disabledWrites;
    for (uint32_t i = 2u; i < 40u; ++i)
    {
        GPUInstance row = MakeRow(i);
        row.transform = Matrix4x4::Translation({static_cast<float>(i), 2.0f, 0.0f});
        disabledWrites.push_back({i, row});
    }
    scene->UpdateInstances(disabledWrites, RunRangesConcurrentlyInReverse);
    EXPECT_EQ(scene->GetChangedInstanceSlotCount(), 0u);
    EXPECT_FALSE(scene->ReadChangedInstanceSlotsSince(0u, readSlots));

    // EnableChangedSlotLog is idempotent and invalidates pre-enable cursors.
    scene->EnableChangedSlotLog();
    EXPECT_TRUE(scene->IsChangedSlotLogEnabled());
    const uint64_t cursorAfterEnable = scene->GetChangedInstanceSlotCount();
    EXPECT_GT(cursorAfterEnable, 0u);
    EXPECT_FALSE(scene->ReadChangedInstanceSlotsSince(0u, readSlots));
    scene->EnableChangedSlotLog();
    EXPECT_EQ(scene->GetChangedInstanceSlotCount(), cursorAfterEnable);

    // Small parallel batch (< 256 changed rows per range): flushed inside the shared range lock.
    std::vector<GPUScene::InstanceWrite> smallWrites;
    std::vector<uint32_t> expectedSmall;
    for (uint32_t i = 0u; i < 64u; ++i)
    {
        GPUInstance row = MakeRow(i);
        row.transform = Matrix4x4::Translation({static_cast<float>(i), 4.0f, 0.0f});
        smallWrites.push_back({i, row});
        expectedSmall.push_back(i);
    }
    scene->UpdateInstances(smallWrites, RunRangesConcurrentlyInReverse);
    ASSERT_TRUE(scene->ReadChangedInstanceSlotsSince(cursorAfterEnable, readSlots));
    std::sort(readSlots.begin(), readSlots.end());
    EXPECT_EQ(readSlots, expectedSmall);

    // Large parallel batch (> 256 changed rows per range) spills cleanly across 5 concurrent ranges.
    const uint64_t cursorBeforeSpill = scene->GetChangedInstanceSlotCount();
    std::vector<GPUScene::InstanceWrite> spillWrites;
    std::vector<uint32_t> expectedSpill;
    spillWrites.reserve(kRowCount);
    expectedSpill.reserve(kRowCount);
    for (uint32_t i = 0u; i < kRowCount; ++i)
    {
        GPUInstance row = MakeRow(i);
        row.transform = Matrix4x4::Translation({static_cast<float>(i), 8.0f, 0.0f});
        spillWrites.push_back({i, row});
        expectedSpill.push_back(i);
    }
    scene->UpdateInstances(spillWrites, RunRangesConcurrentlyInReverse);
    ASSERT_TRUE(scene->ReadChangedInstanceSlotsSince(cursorBeforeSpill, readSlots));
    std::sort(readSlots.begin(), readSlots.end());
    EXPECT_EQ(readSlots, expectedSpill);

    // Shutdown disables the log and invalidates cursors.
    const uint64_t cursorBeforeShutdown = scene->GetChangedInstanceSlotCount();
    scene->Shutdown();
    EXPECT_FALSE(scene->IsChangedSlotLogEnabled());
    EXPECT_FALSE(scene->ReadChangedInstanceSlotsSince(cursorBeforeShutdown, readSlots));
}

} // namespace
