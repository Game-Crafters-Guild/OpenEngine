// Capacity contract tests for GPUScene's mesh GPU table, its instance rows and the
// device-level UpdateBuffer bounds guard: the mesh table is sized from the capacity
// declared to Initialize, uploads never write past a buffer's allocation, an oversized
// device-level update is rejected wholesale, and a clamped mesh upload reports the
// rows it dropped exactly once. The instance buffers and the CPU instance arrays start
// small and grow with the scene; a row past the instance row limit is refused.

#include <gtest/gtest.h>

#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Source/Core/RowPathLimits.h"

#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"

#include "EngineLogCapture.h"
#include "ScopedStdStreamCapture.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

// The row-count/byte-count arithmetic below is written against this stride.
static_assert(sizeof(GPUMesh) == 128, "GPUMesh row size drift breaks the capacity math below");

// Copy rows out and unmap before returning, so no assertion can ever fire while
// the allocation is still mapped. A gtest fatal failure inside a
// MapBuffer/UnmapBuffer bracket aborts the process in VMA's "Allocation was not
// unmapped before destruction" check: exit 3, no [ FAILED ] line, no summary
// block, and every test after it in the binary never runs — a real regression
// here would read as a clean suite.
template <typename Row>
[[nodiscard]] bool ReadRows(IDevice& device, BufferHandle buffer, size_t firstRow, size_t rowCount,
                            Row* out)
{
    const auto* rows = static_cast<const Row*>(device.MapBuffer(buffer));
    if (rows == nullptr)
        return false;
    std::memcpy(out, rows + firstRow, rowCount * sizeof(Row));
    device.UnmapBuffer(buffer);
    return true;
}

// Sums the allocation bytes of the live buffers whose debug name starts with one of `prefixes`,
// and reports the largest one.
struct BufferBytes
{
    uint64_t Total = 0;
    uint64_t Largest = 0;
};

BufferBytes SumBuffersNamed(const IDevice& device, std::initializer_list<std::string_view> prefixes)
{
    BufferBytes out;
    device.DebugEnumerateResources(
        [&](const DebugResourceInfo& info)
        {
            if (info.Type != DebugResourceInfo::Kind::Buffer)
                return;
            for (const std::string_view prefix : prefixes)
            {
                if (std::string_view(info.Name).starts_with(prefix))
                {
                    out.Total += info.Bytes;
                    out.Largest = std::max(out.Largest, info.Bytes);
                    return;
                }
            }
        });
    return out;
}

// The bytes the CPU rows and their scatter-hot mirror hold: 280 of the 281 bytes per row that
// GPUScene keeps (the free-slot flag is not visible).
uint64_t CpuInstanceArrayBytes(const GPUScene& scene)
{
    return scene.GetInstances().capacity() * sizeof(GPUInstance) +
           scene.GetScatterHot().capacity() * sizeof(GPUInstanceScatterHot);
}

class GPUSceneBufferCapacityTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
        {
            GTEST_SKIP() << "No Vulkan device available";
        }
    }

    void TearDown() override
    {
        if (m_Scene)
            m_Scene->Shutdown();
        m_Scene.reset();
        if (m_Device)
            m_Device->Shutdown();
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<GPUScene> m_Scene;
};

} // namespace

TEST_F(GPUSceneBufferCapacityTest, OversizedDeviceUpdateIsRejectedWholesale)
{
    BufferDesc desc{};
    desc.size = 64;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.debugName = "CapacityTest_Small";
    const BufferHandle buffer = m_Device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());

    const std::vector<uint8_t> prime(64, 0xA5);
    m_Device->UpdateBuffer(buffer, 0, prime.size(), prime.data());

    // 128 bytes into a 64-byte buffer: must be rejected without writing.
    const std::vector<uint8_t> oversized(128, 0x5A);
    m_Device->UpdateBuffer(buffer, 0, oversized.size(), oversized.data());
    std::vector<uint8_t> afterOversized(prime.size(), 0);
    const bool readAfterOversized =
        ReadRows(*m_Device, buffer, 0, afterOversized.size(), afterOversized.data());

    // Boundary case: offset + size == buffer size is in range and must land.
    const std::vector<uint8_t> tail(32, 0x3C);
    m_Device->UpdateBuffer(buffer, 32, tail.size(), tail.data());
    std::vector<uint8_t> afterTail(tail.size(), 0);
    const bool readAfterTail = ReadRows(*m_Device, buffer, 32, afterTail.size(), afterTail.data());

    m_Device->DestroyBuffer(buffer);

    ASSERT_TRUE(readAfterOversized);
    EXPECT_EQ(std::memcmp(afterOversized.data(), prime.data(), prime.size()), 0)
        << "oversized UpdateBuffer wrote into the buffer instead of rejecting";
    ASSERT_TRUE(readAfterTail);
    EXPECT_EQ(std::memcmp(afterTail.data(), tail.data(), tail.size()), 0)
        << "in-range boundary UpdateBuffer was rejected (guard off-by-one)";
}

TEST_F(GPUSceneBufferCapacityTest, MeshTableIsSizedFromDeclaredCapacity)
{
    // 9000 rows crosses the former 1 MiB placeholder (8192 rows at 128 B/row);
    // the capacity declared to Initialize must be what sizes the GPU table.
    constexpr uint32_t kMaxMeshes = 9000;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(16u, kMaxMeshes));

    for (uint32_t i = 0; i < kMaxMeshes; ++i)
    {
        GPUMesh mesh{};
        mesh.boundingRadius = static_cast<float>(i) + 1.0f;
        mesh.indexCount = i + 1u;
        m_Scene->AddMesh(mesh);
    }
    m_Scene->FlushGPUBuffers();

    // Row 0 first, and fatally: an upload rejected for exceeding the buffer
    // leaves even row 0 unwritten, and on an undersized table the tail row is
    // past the allocation — so this must stop the test before that read.
    GPUMesh firstRow{};
    ASSERT_TRUE(ReadRows(*m_Device, m_Scene->GetMeshBuffer(), 0u, 1u, &firstRow));
    ASSERT_EQ(firstRow.indexCount, 1u);
    ASSERT_FLOAT_EQ(firstRow.boundingRadius, 1.0f);

    GPUMesh lastRow{};
    ASSERT_TRUE(ReadRows(*m_Device, m_Scene->GetMeshBuffer(), kMaxMeshes - 1u, 1u, &lastRow));
    EXPECT_EQ(lastRow.indexCount, kMaxMeshes);
    EXPECT_FLOAT_EQ(lastRow.boundingRadius, static_cast<float>(kMaxMeshes));
}

TEST_F(GPUSceneBufferCapacityTest, UploadBeyondDeclaredCapacityIsClampedNotCorrupting)
{
    // Green-only guard for the clamp path (the red half of this file's
    // red-green story is the sizing test above): exceeding the declared
    // capacity clamps the upload to the table's row count — in-capacity rows
    // still reach the GPU and the flush is not rejected wholesale. The drop
    // report is pinned by ClampedUploadReportsDroppedRowsOnce below.
    constexpr uint32_t kCapacity = 8;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(16u, kCapacity));

    for (uint32_t i = 0; i < kCapacity + 4u; ++i)
    {
        GPUMesh mesh{};
        mesh.indexCount = i + 100u;
        m_Scene->AddMesh(mesh);
    }
    m_Scene->FlushGPUBuffers();

    std::array<GPUMesh, kCapacity> rows{};
    ASSERT_TRUE(ReadRows(*m_Device, m_Scene->GetMeshBuffer(), 0u, rows.size(), rows.data()));
    for (uint32_t i = 0; i < kCapacity; ++i)
        EXPECT_EQ(rows[i].indexCount, i + 100u) << "in-capacity row " << i << " missing";
}

// The clamp's user-facing contract, which nothing else in this file observes:
// the logger's effective level starts at Off and these tests register no sink,
// so the clamp can drop rows in total silence and every other test still passes.
// Pin both halves — the drop IS reported, and reported once rather than per
// flush.
TEST_F(GPUSceneBufferCapacityTest, ClampedUploadReportsDroppedRowsOnce)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto errorCount = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [errorCount](const Logger::LogMessage& msg)
        {
            if (msg.Level == Logger::LogLevel::Error &&
                msg.Message.find("exceed the declared capacity") != std::string::npos)
                errorCount->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    constexpr uint32_t kCapacity = 8;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(16u, kCapacity));

    for (uint32_t i = 0; i < kCapacity + 4u; ++i)
    {
        GPUMesh mesh{};
        mesh.indexCount = i + 1u;
        m_Scene->AddMesh(mesh);
    }
    m_Scene->FlushGPUBuffers();
    Logger::Log::Flush();
    EXPECT_EQ(errorCount->load(), 1) << "rows were dropped without any diagnostic";

    // The overflow persists and one more mesh re-dirties every slot, so the
    // upload runs again: the latch must hold the report at one.
    GPUMesh extra{};
    extra.indexCount = 999u;
    m_Scene->AddMesh(extra);
    m_Scene->FlushGPUBuffers();
    Logger::Log::Flush();
    EXPECT_EQ(errorCount->load(), 1) << "capacity error re-fired; the latch is not holding";

    sinkPtr->UnregisterCallback(callbackId);
}

TEST_F(GPUSceneBufferCapacityTest, SparseBatchPreservesGapsAndRejectsInvalidRanges)
{
    BufferDesc desc{};
    desc.size = 256;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    const auto buffer = m_Device->CreateBuffer(desc);
    ASSERT_TRUE(buffer.IsValid());
    std::array<uint8_t, 256> expected{};
    expected.fill(0xA5);
    m_Device->UpdateBuffer(buffer, 0, expected.size(), expected.data());
    const std::array<uint8_t, 4> value{1, 2, 3, 4};
    const std::array<BufferUpdateRange, 4> ranges{{
        {252, value.size(), value.data()}, {0, value.size(), value.data()},
        {63, value.size(), value.data()}, {0, 0, nullptr}}};
    m_Device->UpdateBufferRanges(buffer, ranges);
    for (const auto& range : ranges)
        if (range.size)
            std::memcpy(expected.data() + range.offset, range.data, range.size);

    // A valid prefix must not land when a later non-empty range is invalid.
    const std::array<uint8_t, 4> badValue{9, 9, 9, 9};
    const std::array<BufferUpdateRange, 2> invalid{{
        {0, badValue.size(), badValue.data()}, {255, value.size(), value.data()}}};
    m_Device->UpdateBufferRanges(buffer, invalid);
    const std::array<BufferUpdateRange, 2> overflow{{
        {0, badValue.size(), badValue.data()}, {SIZE_MAX, value.size(), value.data()}}};
    m_Device->UpdateBufferRanges(buffer, overflow);
    const std::array<BufferUpdateRange, 2> nullData{{
        {0, badValue.size(), badValue.data()}, {32, 1, nullptr}}};
    m_Device->UpdateBufferRanges(buffer, nullData);
    std::array<uint8_t, 256> actual{};
    const bool read = ReadRows(*m_Device, buffer, 0, actual.size(), actual.data());
    m_Device->DestroyBuffer(buffer);
    ASSERT_TRUE(read);
    EXPECT_EQ(actual, expected);
}

TEST_F(GPUSceneBufferCapacityTest, DirtyInstancesConvergeAcrossFrameSlotsWithoutCopyingNeighbours)
{
    constexpr uint32_t count = 4097;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(count, 1));
    std::vector<GPUInstance> expected(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        expected[i].boundingRadius = static_cast<float>(i + 1);
        expected[i].materialIndex = 0;
        expected[i].meshIndex = 0;
        m_Scene->AddInstance(expected[i]);
    }
    const uint32_t slots = m_Device->GetFramesInFlight();
    ASSERT_GT(slots, 1u); // This oracle must exercise a real rotating ring.
    std::vector<std::vector<GPUInstance>> previous(slots);
    const size_t stride = sizeof(GPUInstance) +
        (m_Scene->GetScatterHotBuffer().IsValid() ? sizeof(GPUInstanceScatterHot) : 0);
    for (uint32_t frame = 0; frame < slots * 5; ++frame)
    {
        ASSERT_TRUE(m_Device->BeginFrame());
        const uint32_t slot = m_Device->GetFrameIndex();
        if (frame >= slots && frame < slots * 3)
        {
            // Non-sorted sparse indices, adjacent word boundaries, and the
            // partial final word. Repeated identical writes must cost nothing.
            const std::array<uint32_t, 6> dirty{4096, 64, frame, 127, 63, 128};
            for (uint32_t index : dirty)
            {
                expected[index].boundingRadius += 0.5f;
                m_Scene->UpdateInstance(index, expected[index]);
                m_Scene->UpdateInstance(index, expected[index]);
            }
            if (frame == slots)
                for (uint32_t index = 192; index < 320; ++index)
                {
                    expected[index].boundingRadius += 1.0f;
                    m_Scene->UpdateInstance(index, expected[index]);
                }
        }
        size_t changed = previous[slot].empty() ? count : 0;
        if (!previous[slot].empty())
            for (uint32_t i = 0; i < count; ++i)
                changed += std::memcmp(&previous[slot][i], &expected[i], sizeof(GPUInstance)) != 0;
        const auto before = m_Scene->GetInstanceUploadBytesTotal();
        m_Scene->BeginFrame();
        EXPECT_EQ(m_Scene->GetInstanceUploadBytesTotal() - before, changed * stride) << "frame " << frame;
        std::vector<GPUInstance> actual(count);
        EXPECT_TRUE(ReadRows(*m_Device, m_Scene->GetInstanceBuffer(), 0, count, actual.data()));
        EXPECT_EQ(std::memcmp(actual.data(), expected.data(), count * sizeof(GPUInstance)), 0)
            << "frame " << frame << " slot " << slot;
        if (m_Scene->GetScatterHotBuffer().IsValid())
        {
            std::vector<GPUInstanceScatterHot> hot(count);
            EXPECT_TRUE(ReadRows(*m_Device, m_Scene->GetScatterHotBuffer(), 0, count, hot.data()));
            for (uint32_t i = 0; i < count; ++i)
            {
                const auto row = MakeScatterHot(expected[i]);
                EXPECT_EQ(std::memcmp(&hot[i], &row, sizeof(row)), 0) << "row " << i;
            }
        }
        previous[slot] = expected;
        m_Scene->EndFrame();
        m_Device->Present();
    }
    m_Device->WaitForIdle();
}

TEST_F(GPUSceneBufferCapacityTest, DirtyTailRemovalAndReuseUploadOnlyLiveChangedRows)
{
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(256, 1));
    GPUInstance instance{};
    instance.meshIndex = 0;
    instance.materialIndex = 0;
    instance.boundingRadius = 1.0f;
    for (uint32_t i = 0; i < 256; ++i)
        m_Scene->AddInstance(instance);
    m_Scene->FlushGPUBuffers();
    m_Scene->RemoveInstance(255);
    m_Scene->RemoveInstance(7);
    auto before = m_Scene->GetInstanceUploadBytesTotal();
    const size_t stride = sizeof(GPUInstance) +
        (m_Scene->GetScatterHotBuffer().IsValid() ? sizeof(GPUInstanceScatterHot) : 0);
    m_Scene->FlushGPUBuffers();
    EXPECT_EQ(m_Scene->GetInstanceUploadBytesTotal() - before, stride);
    GPUInstance tombstone{};
    ASSERT_TRUE(ReadRows(*m_Device, m_Scene->GetInstanceBuffer(), 7, 1, &tombstone));
    EXPECT_EQ(tombstone.meshIndex, 0xFFFFFFFFu);
    EXPECT_EQ(m_Scene->AddInstance(instance), 7u);
    EXPECT_EQ(m_Scene->AddInstance(instance), 255u);
    before = m_Scene->GetInstanceUploadBytesTotal();
    m_Scene->FlushGPUBuffers();
    EXPECT_EQ(m_Scene->GetInstanceUploadBytesTotal() - before, 2 * stride);
    std::vector<uint32_t> all(256);
    for (uint32_t i = 0; i < 256; ++i)
        all[i] = i;
    m_Scene->RemoveInstances(all);
    before = m_Scene->GetInstanceUploadBytesTotal();
    m_Scene->FlushGPUBuffers();
    EXPECT_EQ(m_Scene->GetInstanceUploadBytesTotal(), before);
    EXPECT_EQ(m_Scene->AddInstance(instance), 0u);
    m_Scene->FlushGPUBuffers();
    EXPECT_EQ(m_Scene->GetInstanceUploadBytesTotal() - before, stride);
}

// A row past the limit is refused at AddInstance: it gets no slot, so no culling dispatch or
// upload covers it, and every row under the limit reaches the GPU. A freed slot takes a new row.
// The limit of 70 sits inside a dirty word, so the upload covers a partial final word.
TEST_F(GPUSceneBufferCapacityTest, RowPastTheLimitIsRefusedAndRowsUnderItReachTheGpu)
{
    constexpr uint32_t kLimit = 70;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(kLimit, 1u));
    std::vector<GPUInstance> expected(kLimit);
    for (uint32_t i = 0; i < kLimit; ++i)
    {
        expected[i].meshIndex = 0u;
        expected[i].materialIndex = 0u;
        expected[i].boundingRadius = static_cast<float>(i + 1u);
        ASSERT_EQ(m_Scene->AddInstance(expected[i]), i);
    }
    GPUInstance extra{};
    extra.meshIndex = 0u;
    extra.materialIndex = 0u;
    extra.boundingRadius = 1000.0f;

    EXPECT_EQ(m_Scene->AddInstance(extra), GPUScene::kInvalidInstanceIndex) << "a row past the limit got a slot";
    EXPECT_EQ(m_Scene->GetInstanceCount(), kLimit)
        << "a refused row joined the rows that the culling dispatches cover";
    EXPECT_EQ(m_Scene->GetLiveInstanceCount(), kLimit);

    m_Scene->FlushGPUBuffers();
    EXPECT_GE(m_Scene->GetInstanceCapacity(), m_Scene->GetInstanceCount())
        << "the instance buffer holds fewer rows than the dispatches read";
    std::array<GPUInstance, kLimit> actual{};
    ASSERT_TRUE(ReadRows(*m_Device, m_Scene->GetInstanceBuffer(), 0, actual.size(), actual.data()));
    EXPECT_EQ(std::memcmp(actual.data(), expected.data(), sizeof(actual)), 0)
        << "a row under the limit did not reach the GPU";
    if (m_Scene->GetScatterHotBuffer().IsValid())
    {
        std::array<GPUInstanceScatterHot, kLimit> hot{};
        ASSERT_TRUE(ReadRows(*m_Device, m_Scene->GetScatterHotBuffer(), 0, hot.size(), hot.data()));
        for (uint32_t i = 0; i < kLimit; ++i)
        {
            const auto row = MakeScatterHot(expected[i]);
            EXPECT_EQ(std::memcmp(&hot[i], &row, sizeof(row)), 0) << "scatter row " << i;
        }
    }

    m_Scene->RemoveInstance(3u);
    EXPECT_EQ(m_Scene->AddInstance(extra), 3u) << "a freed slot under the limit was not reused";
    EXPECT_EQ(m_Scene->AddInstance(extra), GPUScene::kInvalidInstanceIndex);
}

// The GPU scene logs the first row it refuses, whoever asked: a caller that asks again every frame adds no
// line. A row that frees and fills before the buffer update keeps the episode; a slot that is still free at an
// update in a frame that refused no row ends it, so the next refusal logs again. Each frame starts at
// AdvanceFrameSlot, as each tick does.
TEST_F(GPUSceneBufferCapacityTest, FirstRefusedRowOfAnEpisodeLogsOnce)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    constexpr uint32_t kLimit = 4u;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(kLimit, 1u));
    GPUInstance row{};
    row.meshIndex = 0u;
    row.materialIndex = 0u;
    for (uint32_t i = 0; i < kLimit; ++i)
        ASSERT_EQ(m_Scene->AddInstance(row), i);

    // Each frame refuses a row, then the buffer update finds the scene still full: the episode goes on.
    for (uint32_t frame = 0; frame < 3u; ++frame)
    {
        m_Scene->AdvanceFrameSlot();
        EXPECT_EQ(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
        m_Scene->FlushGPUBuffers();
    }
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "4 instance rows"), 1u)
        << "a refused row must log one error, not one per call";

    m_Scene->AdvanceFrameSlot();
    m_Scene->RemoveInstance(1u);
    EXPECT_EQ(m_Scene->AddInstance(row), 1u);
    EXPECT_EQ(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
    m_Scene->FlushGPUBuffers();
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "4 instance rows"), 1u)
        << "a row that frees and fills in one frame must not start a new episode";

    m_Scene->AdvanceFrameSlot();
    m_Scene->RemoveInstance(2u);
    m_Scene->FlushGPUBuffers();
    m_Scene->AdvanceFrameSlot();
    EXPECT_EQ(m_Scene->AddInstance(row), 2u);
    EXPECT_EQ(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "4 instance rows"), 2u)
        << "a refusal after a slot stayed free across an update must log again";

    // A freed tail slot is trimmed from the rows, not listed as free; it is room all the same.
    m_Scene->AdvanceFrameSlot();
    m_Scene->RemoveInstance(kLimit - 1u);
    m_Scene->FlushGPUBuffers();
    m_Scene->AdvanceFrameSlot();
    EXPECT_EQ(m_Scene->AddInstance(row), kLimit - 1u);
    EXPECT_EQ(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "4 instance rows"), 3u)
        << "a refusal after a trimmed tail slot stayed free across an update must log again";
}

// A frame that refused a row keeps the episode even when a row frees after its adds (an immediate destroy after
// the extraction): the update finds room, but the episode ends only at an update in a frame that refused no row.
// A game that does this every frame logs once.
TEST_F(GPUSceneBufferCapacityTest, ARowFreedAfterAFramesRefusalKeepsTheEpisode)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    constexpr uint32_t kLimit = 4u;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(kLimit, 1u));
    GPUInstance row{};
    row.meshIndex = 0u;
    row.materialIndex = 0u;
    for (uint32_t i = 0; i < kLimit; ++i)
        ASSERT_EQ(m_Scene->AddInstance(row), i);

    for (uint32_t frame = 0; frame < 3u; ++frame)
    {
        m_Scene->AdvanceFrameSlot();
        if (frame > 0u)
        {
            EXPECT_EQ(m_Scene->AddInstance(row), 1u) << "frame " << frame;
        }
        EXPECT_EQ(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
        m_Scene->RemoveInstance(1u);
        m_Scene->FlushGPUBuffers();
    }
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "4 instance rows"), 1u)
        << "a row freed after a refusal in the same frame must not start a new episode";

    m_Scene->AdvanceFrameSlot();
    EXPECT_EQ(m_Scene->AddInstance(row), 1u);
    m_Scene->RemoveInstance(2u);
    m_Scene->FlushGPUBuffers();
    m_Scene->AdvanceFrameSlot();
    EXPECT_EQ(m_Scene->AddInstance(row), 2u);
    EXPECT_EQ(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "4 instance rows"), 2u)
        << "a frame with room and no refusal must end the episode";
}

// A frame that only refuses a row runs no buffer update (its slot is clean). A later frame that frees rows and runs
// its one update, with no refusal of its own, ends the episode, so a refusal in a later frame logs again.
TEST_F(GPUSceneBufferCapacityTest, ARefusalInAFrameWithNoUpdateDoesNotKeepALaterEpisode)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    constexpr uint32_t kLimit = 4u;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(kLimit, 1u));
    GPUInstance row{};
    row.meshIndex = 0u;
    row.materialIndex = 0u;
    for (uint32_t i = 0; i < kLimit; ++i)
        ASSERT_EQ(m_Scene->AddInstance(row), i);
    m_Scene->FlushGPUBuffers();

    m_Scene->AdvanceFrameSlot();
    EXPECT_EQ(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
    EXPECT_FALSE(m_Scene->IsDirty()) << "a refusal must leave the slot clean, so the frame runs no update";

    m_Scene->AdvanceFrameSlot();
    m_Scene->RemoveInstance(1u);
    m_Scene->RemoveInstance(2u);
    m_Scene->FlushGPUBuffers();

    m_Scene->AdvanceFrameSlot();
    EXPECT_NE(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
    EXPECT_NE(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
    EXPECT_EQ(m_Scene->AddInstance(row), GPUScene::kInvalidInstanceIndex);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "4 instance rows"), 2u)
        << "an old frame's refusal kept the episode past an update that found room";
}

// The row limit fits one storage-buffer binding of the instance table and kMaxInstanceRows, and a
// smaller requested limit comes back unchanged.
TEST_F(GPUSceneBufferCapacityTest, RowLimitFitsTheDeviceBindingAndKeepsASmallerRequest)
{
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(GPUScene::kMaxInstanceRows, GPUScene::kMaxMeshRows));
    const uint64_t limit = m_Scene->GetInstanceRowLimit();
    RecordProperty("instanceRowLimit", std::to_string(limit));
    EXPECT_GT(limit, 0u);
    EXPECT_LE(limit, uint64_t{GPUScene::kMaxInstanceRows});
    const size_t bindingBytes = m_Device->GetCapabilities().maxStorageBufferBindingSize;
    if (bindingBytes != 0)
    {
        EXPECT_LE(limit * sizeof(GPUInstance), uint64_t{bindingBytes}) << "the instance table outgrows one binding";
    }
    m_Scene->Shutdown();

    constexpr uint32_t kSmallLimit = 70u;
    ASSERT_TRUE(m_Scene->Initialize(kSmallLimit, 1u));
    EXPECT_EQ(m_Scene->GetInstanceRowLimit(), kSmallLimit);
}

// Initialize takes the row limit that ComputeInstanceRowLimit gives for the device's own limits.
TEST_F(GPUSceneBufferCapacityTest, RowLimitIsTheLimitOfTheDeviceCapabilities)
{
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(GPUScene::kMaxInstanceRows, GPUScene::kMaxMeshRows));
    const InstanceRowLimit expected =
        ComputeInstanceRowLimit(m_Device->GetCapabilities(), GPUScene::kMaxInstanceRows);
    RecordProperty("instanceRowLimitTerm", std::to_string(static_cast<int>(expected.Term)));
    EXPECT_EQ(m_Scene->GetInstanceRowLimit(), expected.Rows);
}

namespace
{
// Capabilities that state no limit of the row path: the storage-buffer binding range is not reported,
// and the dispatch width and the indirect draw count keep their member initializers.
RenderingDeviceCapabilities CapabilitiesWithNoRowPathLimit()
{
    RenderingDeviceCapabilities capabilities{};
    capabilities.maxStorageBufferBindingSize = 0;
    return capabilities;
}
} // namespace

TEST(InstanceRowLimit, AStateOfNoLimitLeavesTheEngineMaximumAndTheRequest)
{
    const RenderingDeviceCapabilities capabilities = CapabilitiesWithNoRowPathLimit();
    const InstanceRowLimit engine = ComputeInstanceRowLimit(capabilities, 1u << 25);
    EXPECT_EQ(engine.Rows, GPUScene::kMaxInstanceRows);
    EXPECT_EQ(engine.Term, InstanceRowLimitTerm::EngineMaximum);

    const InstanceRowLimit requested = ComputeInstanceRowLimit(capabilities, 70u);
    EXPECT_EQ(requested.Rows, 70u);
    EXPECT_EQ(requested.Term, InstanceRowLimitTerm::Requested);
}

TEST(InstanceRowLimit, TheStorageBindingRangeHoldsOneInstanceTable)
{
    RenderingDeviceCapabilities capabilities = CapabilitiesWithNoRowPathLimit();
    capabilities.maxStorageBufferBindingSize = 128ull << 20;
    const InstanceRowLimit limit =
        ComputeInstanceRowLimit(capabilities, GPUScene::kMaxInstanceRows);
    EXPECT_EQ(limit.Rows, (128u << 20) / sizeof(GPUInstance));
    EXPECT_EQ(limit.Term, InstanceRowLimitTerm::StorageBindingRange);
}

// The culling and the scatter dispatch one invocation per row in groups of 64 in the first dimension.
TEST(InstanceRowLimit, TheDispatchWidthHoldsOneInvocationPerRow)
{
    RenderingDeviceCapabilities capabilities = CapabilitiesWithNoRowPathLimit();
    capabilities.maxComputeWorkGroupCountX = 65535u;
    const InstanceRowLimit limit =
        ComputeInstanceRowLimit(capabilities, GPUScene::kMaxInstanceRows);
    EXPECT_EQ(limit.Rows, 65535u * 64u);
    EXPECT_EQ(limit.Term, InstanceRowLimitTerm::DispatchWidth);
}

// One batch can hold every row, and each row is one draw record of one indirect draw call.
TEST(InstanceRowLimit, TheIndirectDrawCountHoldsOneRecordPerRow)
{
    RenderingDeviceCapabilities capabilities = CapabilitiesWithNoRowPathLimit();
    capabilities.maxDrawIndirectCount = 65535u;
    const InstanceRowLimit limit =
        ComputeInstanceRowLimit(capabilities, GPUScene::kMaxInstanceRows);
    EXPECT_EQ(limit.Rows, 65535u);
    EXPECT_EQ(limit.Term, InstanceRowLimitTerm::IndirectDrawCount);
}

// Equal terms name the earlier term: 1,024 workgroups of 64 rows equal 65,536 draws, and 2^24 requested rows
// equal the engine maximum.
TEST(InstanceRowLimit, ATieKeepsTheEarlierTerm)
{
    RenderingDeviceCapabilities capabilities = CapabilitiesWithNoRowPathLimit();
    capabilities.maxComputeWorkGroupCountX = 1024u;
    capabilities.maxDrawIndirectCount = 65536u;
    EXPECT_EQ(ComputeInstanceRowLimit(capabilities, GPUScene::kMaxInstanceRows).Term, InstanceRowLimitTerm::DispatchWidth);
    EXPECT_EQ(ComputeInstanceRowLimit(CapabilitiesWithNoRowPathLimit(), GPUScene::kMaxInstanceRows).Term,
              InstanceRowLimitTerm::Requested);
}

// The row limit is a limit, not an allocation: a small scene gets small instance-sized buffers.
// The mesh tables are sized from maxMeshes and are not counted here.
TEST_F(GPUSceneBufferCapacityTest, SmallSceneAllocatesInstanceBuffersFromItsSize)
{
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(GPUScene::kMaxInstanceRows, GPUScene::kMaxMeshRows));
    GPUInstance instance{};
    instance.meshIndex = 0u;
    instance.materialIndex = 0u;
    for (uint32_t i = 0; i < 100u; ++i)
        m_Scene->AddInstance(instance);
    m_Scene->FlushGPUBuffers();

    constexpr uint64_t kBound = 32ull * 1024ull * 1024ull;
    const BufferBytes bytes = SumBuffersNamed(
        *m_Device, {"GPUScene_InstanceBuffer", "GPUScene_ScatterHotBuffer"});
    EXPECT_GT(bytes.Total, 0u);
    EXPECT_LT(bytes.Total, kBound) << "a 100-instance scene allocated " << bytes.Total
                                   << " bytes of instance-sized GPU buffers";
}

// 40,000 instances grow each frame slot in one step from the first capacity, 16,384 to 65,536:
// every slot grows on its own turn and every row reaches each slot's buffer.
TEST_F(GPUSceneBufferCapacityTest, InstanceBuffersGrowToHoldTheScene)
{
    constexpr uint32_t kCount = 40000u;
    constexpr uint64_t kGrownBytes = 65536ull * sizeof(GPUInstance);
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(GPUScene::kMaxInstanceRows, GPUScene::kMaxMeshRows));
    std::vector<GPUInstance> expected(kCount);
    for (uint32_t i = 0; i < kCount; ++i)
    {
        expected[i].meshIndex = 0u;
        expected[i].materialIndex = 0u;
        expected[i].boundingRadius = static_cast<float>(i + 1u);
        m_Scene->AddInstance(expected[i]);
    }

    const uint32_t slots = m_Device->GetFramesInFlight();
    std::vector<GPUInstance> actual(kCount);
    for (uint32_t frame = 0; frame < slots * 2u; ++frame)
    {
        ASSERT_TRUE(m_Device->BeginFrame());
        m_Scene->BeginFrame();
        const bool read = ReadRows(*m_Device, m_Scene->GetInstanceBuffer(), 0u, kCount, actual.data());
        m_Scene->EndFrame();
        m_Device->Present();
        ASSERT_TRUE(read) << "frame " << frame;
        ASSERT_EQ(std::memcmp(actual.data(), expected.data(), kCount * sizeof(GPUInstance)), 0)
            << "frame " << frame << ": a row did not reach the GPU";
    }
    m_Device->WaitForIdle();

    const BufferBytes bytes = SumBuffersNamed(*m_Device, {"GPUScene_InstanceBuffer"});
    EXPECT_EQ(bytes.Largest, kGrownBytes) << "the instance buffer did not grow to the next power of two";
}

// One row past the first capacity of 16,384 grows every frame slot, and the last row reaches each slot.
TEST_F(GPUSceneBufferCapacityTest, OneRowPastTheFirstCapacityGrowsEverySlot)
{
    constexpr uint32_t kCount = 16385u;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(GPUScene::kMaxInstanceRows, GPUScene::kMaxMeshRows));
    GPUInstance last{};
    for (uint32_t i = 0; i < kCount; ++i)
    {
        last.boundingRadius = static_cast<float>(i + 1u);
        m_Scene->AddInstance(last);
    }

    const uint32_t slots = m_Device->GetFramesInFlight();
    for (uint32_t frame = 0; frame < slots; ++frame)
    {
        ASSERT_TRUE(m_Device->BeginFrame());
        m_Scene->BeginFrame();
        const uint32_t capacity = m_Scene->GetInstanceCapacity();
        GPUInstance actual{};
        const bool read = capacity >= kCount &&
                          ReadRows(*m_Device, m_Scene->GetInstanceBuffer(), kCount - 1u, 1u, &actual);
        m_Scene->EndFrame();
        m_Device->Present();
        ASSERT_GE(capacity, kCount) << "frame " << frame;
        ASSERT_TRUE(read) << "frame " << frame;
        EXPECT_EQ(std::memcmp(&actual, &last, sizeof(GPUInstance)), 0) << "frame " << frame;
    }
    m_Device->WaitForIdle();
}

// The CPU instance arrays start at the GPU buffers' first capacity of 16,384 rows, not at the
// row limit. The XML records the bytes at start.
TEST_F(GPUSceneBufferCapacityTest, CpuInstanceArraysStartAtTheFirstCapacity)
{
    constexpr size_t kFirstCapacityRows = 16384u;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(GPUScene::kMaxInstanceRows, GPUScene::kMaxMeshRows));
    const uint64_t bytes = CpuInstanceArrayBytes(*m_Scene);
    RecordProperty("cpuInstanceArrayBytesAtStart", std::to_string(bytes));
    EXPECT_EQ(m_Scene->GetInstances().capacity(), kFirstCapacityRows) << bytes << " bytes at start";
    EXPECT_LE(m_Scene->GetScatterHot().capacity(), kFirstCapacityRows) << bytes << " bytes at start";
}

// 40,000 rows double the CPU arrays from 16,384 to 65,536, the capacity the GPU buffers grow to,
// and every row and its scatter-hot mirror is kept.
TEST_F(GPUSceneBufferCapacityTest, CpuInstanceArraysGrowToHoldTheScene)
{
    constexpr uint32_t kCount = 40000u;
    constexpr size_t kGrownRows = 65536u;
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(GPUScene::kMaxInstanceRows, GPUScene::kMaxMeshRows));
    std::vector<GPUInstance> expected(kCount);
    for (uint32_t i = 0; i < kCount; ++i)
    {
        expected[i].meshIndex = 0u;
        expected[i].materialIndex = 0u;
        expected[i].boundingRadius = static_cast<float>(i + 1u);
        m_Scene->AddInstance(expected[i]);
    }

    const std::vector<GPUInstance>& rows = m_Scene->GetInstances();
    ASSERT_EQ(rows.size(), kCount);
    EXPECT_EQ(rows.capacity(), kGrownRows);
    EXPECT_EQ(std::memcmp(rows.data(), expected.data(), kCount * sizeof(GPUInstance)), 0)
        << "a row was lost or changed when the CPU array grew";

    const std::vector<GPUInstanceScatterHot>& hot = m_Scene->GetScatterHot();
    if (hot.empty())
        return; // GE_SCATTER_COMPACT=0 keeps no mirror.
    ASSERT_EQ(hot.size(), kCount);
    EXPECT_EQ(hot.capacity(), kGrownRows);
    for (uint32_t i = 0; i < kCount; ++i)
    {
        const GPUInstanceScatterHot row = MakeScatterHot(expected[i]);
        ASSERT_EQ(std::memcmp(&hot[i], &row, sizeof(row)), 0) << "scatter row " << i;
    }
}

// Steady frames reallocate no CPU instance array: an update writes in place, and a tail row
// removed and added again reuses the capacity. The count is of data() moves, not a clock.
TEST_F(GPUSceneBufferCapacityTest, SteadyFramesReallocateNoCpuInstanceArray)
{
    constexpr uint32_t kCount = 16385u; // One row past the first capacity: the arrays grew once.
    m_Scene = std::make_unique<GPUScene>(m_Device.get());
    ASSERT_TRUE(m_Scene->Initialize(GPUScene::kMaxInstanceRows, GPUScene::kMaxMeshRows));
    GPUInstance instance{};
    instance.meshIndex = 0u;
    instance.materialIndex = 0u;
    for (uint32_t i = 0; i < kCount; ++i)
        m_Scene->AddInstance(instance);

    const GPUInstance* rows = m_Scene->GetInstances().data();
    const GPUInstanceScatterHot* hot = m_Scene->GetScatterHot().data();
    uint32_t reallocations = 0;
    const uint32_t slots = m_Device->GetFramesInFlight();
    for (uint32_t frame = 0; frame < slots * 3u; ++frame)
    {
        ASSERT_TRUE(m_Device->BeginFrame());
        instance.boundingRadius = static_cast<float>(frame + 1u);
        m_Scene->UpdateInstance(frame, instance);
        m_Scene->RemoveInstance(kCount - 1u);
        EXPECT_EQ(m_Scene->AddInstance(instance), kCount - 1u) << "frame " << frame;
        m_Scene->BeginFrame();
        m_Scene->EndFrame();
        m_Device->Present();
        reallocations += m_Scene->GetInstances().data() != rows;
        reallocations += m_Scene->GetScatterHot().data() != hot;
        rows = m_Scene->GetInstances().data();
        hot = m_Scene->GetScatterHot().data();
    }
    m_Device->WaitForIdle();
    EXPECT_EQ(reallocations, 0u);
}

// A scene's start-up goes to the logger at Debug and never to stdout or stderr, where no log level
// reaches it: a suite builds hundreds of scenes.
TEST_F(GPUSceneBufferCapacityTest, StartupIsLoggedAtDebugAndNotPrinted)
{
    constexpr const char* kSinkLiveLine = "StartupIsLoggedAtDebugAndNotPrinted: capture sink live";
    std::vector<std::string> lines;
    std::string streamOutput;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Debug);
        Logger::Log::Debug(kSinkLiveLine);
        {
            TestLog::ScopedStdStreamCapture streams;
            m_Scene = std::make_unique<GPUScene>(m_Device.get());
            ASSERT_TRUE(m_Scene->Initialize(64u, 1u));
            streamOutput = streams.Text();
        }
        Logger::Log::Flush();
        ASSERT_EQ(TestLog::CountLinesContaining(lines, kSinkLiveLine), 1u) << "the Debug capture was not live";
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "GPUScene: initialized"), 1u)
            << "the start-up is not logged at Debug";
    }
    EXPECT_EQ(streamOutput.find("GPU"), std::string::npos)
        << "the scene's start-up reached stdout or stderr:\n" << streamOutput;
}
