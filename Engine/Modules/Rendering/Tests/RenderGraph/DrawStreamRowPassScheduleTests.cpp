// The row passes through the real schedule: ScheduleUnifiedScatter with draw consolidation over one run of many rows,
// for a color slice with a crossfade tail and shadow cascades that split their casters by class. The draw count, the
// records and the CPU reading of every region against the instances of the scene.

#include "Core/RowPassRecorder.h"
#include "FramePools.h"
#include "RecordingCommandList.h"
#include "RGRecordStubDevice.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Tests/TestUtils.h"
#if defined(RENDERING_HAS_VULKAN)
#include "Vulkan/VulkanDevice/VulkanDevice.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

#if defined(RENDERING_HAS_VULKAN)

using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;

namespace
{
constexpr uint32_t kViewId = 1u;
constexpr uint32_t kMeshes = 300u; // rows of the one run: more than two blocks of the row sums
constexpr uint32_t kRecordWords = 5u; // VkDrawIndexedIndirectCommand
constexpr uint32_t kFirstIndexWord = 2u;
constexpr uint32_t kFirstInstanceWord = 4u;
constexpr uint32_t kIndicesPerMesh = 6u; // two levels of one triangle, so a record's first index names its mesh
constexpr uint32_t kCascades = 2u;
// Radius 1 and projection scale 1: the coverage is 1 / distance, and the first level ends at 0.1.
constexpr float kFarDistance = 11.0f;
constexpr float kNearDistance = 5.0f;

std::vector<uint8_t> StagedShader(const char* name)
{
    return Utils::ReadFile(GameEngine::Rendering::Tests::TestShaderPathResolver(name).string());
}

// The builder's record buffer is not a copy source. This device makes it one, so that a test can read it.
class RecordReadDevice final : public VulkanDevice
{
  public:
    BufferHandle CreateBuffer(const BufferDesc& desc) override
    {
        BufferDesc readable = desc;
        if (desc.debugName && std::string_view(desc.debugName) == "GPUDrawStream.SharedRecords")
            readable.usage |= static_cast<uint32_t>(BufferUsage::TransferSrc);
        return VulkanDevice::CreateBuffer(readable);
    }
};

// Mesh m has 1 to 4 instances, and some rows have no visible one. Every third instance is a dynamic caster.
struct SceneInstance
{
    uint32_t mesh = 0;
    bool     visible = false;
    bool     dynamic = false;
};

std::vector<SceneInstance> MakeSceneInstances()
{
    std::vector<SceneInstance> instances;
    for (uint32_t mesh = 0; mesh < kMeshes; ++mesh)
        for (uint32_t i = 0; i < 1u + mesh % 4u; ++i)
            instances.push_back({mesh, mesh % 7u != 0u && (mesh + i) % 5u != 0u, instances.size() % 3u == 0u});
    return instances;
}

// What a region must draw: the records of each mesh, in mesh order.
using MeshRecords = std::array<uint32_t, kMeshes>;

template <typename Predicate>
MeshRecords CountVisible(const std::vector<SceneInstance>& instances, Predicate counts)
{
    MeshRecords records{};
    for (const SceneInstance& instance : instances)
        records[instance.mesh] += instance.visible && counts(instance) ? 1u : 0u;
    return records;
}

uint32_t Total(const MeshRecords& records)
{
    uint32_t total = 0;
    for (const uint32_t count : records)
        total += count;
    return total;
}

void ExpectSameConstants(const GPUDrawStreamBuilder::RowPassPushConstants& found,
                         const GPUDrawStreamBuilder::RowPassPushConstants& expected)
{
    EXPECT_EQ(found.recordCount, expected.recordCount);
    EXPECT_EQ(found.rowCount, expected.rowCount);
    EXPECT_EQ(found.cursorBase, expected.cursorBase);
    EXPECT_EQ(found.countBase, expected.countBase);
    EXPECT_EQ(found.srcRecordBase, expected.srcRecordBase);
    EXPECT_EQ(found.dstRecordBase, expected.dstRecordBase);
    EXPECT_EQ(found.pairedRecords, expected.pairedRecords);
    EXPECT_EQ(found.rowSumBase, expected.rowSumBase);
    EXPECT_EQ(found.recordSumWord, expected.recordSumWord);
}

class RowPassScheduleTest : public ::testing::Test
{
  protected:
    struct Region
    {
        GPUDrawStreamBuilder::BatchDrawSegment segment{};
        BufferHandle                           readback{}; // the draw count, then the records
    };

    void SetUp() override
    {
        DeviceDesc desc{};
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableDynamicRendering = true;
        m_HasDevice = m_Device.Initialize(desc);
        if (!m_HasDevice)
            GTEST_SKIP() << "no headless device available";
        GPUScene::SetCullingShaderLoader(&StagedShader);
        GPUDrawStreamBuilder::SetShaderLoader(&StagedShader);
        m_Pools = std::make_unique<RenderGraph::Test::FramePools>(&m_Device);
        m_Frame = std::make_unique<RGFrame>(&m_Device, &m_Pools->Persistent, &m_Pools->Transient, &m_Pools->Ring);
        m_Scene = std::make_unique<GPUScene>(&m_Device);
        m_Builder = std::make_unique<GPUDrawStreamBuilder>(&m_Device);
        ASSERT_TRUE(m_Scene->Initialize(4096u, 512u));
        ASSERT_TRUE(m_Builder->Initialize());
        FillScene();
    }

    void TearDown() override
    {
        if (!m_HasDevice)
            return;
        m_Device.WaitForIdle();
        if (m_Visibility.IsValid())
            m_Device.DestroyBuffer(m_Visibility);
        m_Builder.reset();
        m_Scene.reset();
        m_Frame.reset();
        m_Pools.reset();
        m_Device.Shutdown();
    }

    void FillScene()
    {
        for (uint32_t m = 0; m < kMeshes; ++m)
        {
            GPUMesh mesh{};
            mesh.indexCount = 3u;
            mesh.vertexCount = 3u;
            mesh.lodCount = 2u;
            mesh.boundingRadius = 1.0f;
            mesh.lodIndexCount[0] = 3u;
            mesh.lodIndexOffset[0] = kIndicesPerMesh * m;
            mesh.lodIndexCount[1] = 3u;
            mesh.lodIndexOffset[1] = kIndicesPerMesh * m + 3u;
            mesh.lodThreshold[0] = 0.1f;
            ASSERT_EQ(m_Scene->AddMesh(mesh), m);
        }
        std::vector<uint32_t> visible;
        for (const SceneInstance& instance : m_Instances)
        {
            GPUInstance row{};
            row.meshIndex = instance.mesh;
            row.boundingRadius = 1.0f;
            row.flags = kInstanceFlagCastsShadows | (instance.dynamic ? kInstanceFlagShadowDynamic : 0u);
            m_Scene->AddInstance(row);
            visible.push_back(instance.visible ? 1u : 0u);
        }
        m_Scene->FlushGPUBuffers();
        BufferDesc desc{};
        desc.size = visible.size() * sizeof(uint32_t);
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        m_Visibility = m_Device.CreateBuffer(desc);
        ASSERT_TRUE(m_Visibility.IsValid());
        m_Device.UpdateBuffer(m_Visibility, 0, desc.size, visible.data());
    }

    // One app frame. All meshes are in one pool group, so each slice has one run. `read` gets the regions to copy
    // back: the color head and tail, then the heads, the static and the dynamic class of each cascade.
    void RunFrame(float distance, std::vector<Region>* read)
    {
        m_Builder->BeginArenaFrame();
        m_Builder->SetFrameTimeSeconds(1.0f); // a held clock: a fade that starts never ends
        m_Frame->BeginFrame(m_FrameIndex++);
        const RGBuffer visibility = m_Frame->ImportExternalBuffer("Visibility", m_Visibility);
        const GPUScene::GPUSceneFrameRG scene = m_Scene->ImportFrameResources(*m_Frame);

        GPUDrawStreamBuilder::SliceRegistration color{};
        color.viewId = kViewId;
        color.lod.projection.ScaleY = 1.0f;
        color.lod.cameraPos.x = distance;
        color.lod.crossfadeDuration = 0.25f;
        m_Builder->RegisterSlice(color);
        for (uint32_t cascade = 0; cascade < kCascades; ++cascade)
        {
            GPUDrawStreamBuilder::SliceRegistration shadow{};
            shadow.viewId = kViewId;
            shadow.cascadeIndex = static_cast<uint8_t>(cascade);
            shadow.table = GPUDrawStreamBuilder::SliceTable::Shadow;
            shadow.splitsCasterClasses = true;
            m_Builder->RegisterSlice(shadow);
        }
        std::vector<uint32_t> meshOrder(kMeshes);
        for (uint32_t m = 0; m < kMeshes; ++m)
            meshOrder[m] = m;
        const std::vector<uint32_t> poolGroup(kMeshes, 0u);
        const std::array<uint8_t, 1> depthClass{static_cast<uint8_t>(MaterialDepthClass::EligibleSingleSided)};
        const RGBuffer ordering = m_Builder->ScheduleUnifiedScatter(
            *m_Frame, "RowPasses", /*rgPassPhase=*/0, visibility, scene.Instances, scene.ScatterHot, scene.FarSpheres,
            scene.Meshes, m_Scene->GetBatchRegistry(), depthClass, /*materialColorClass=*/{}, meshOrder, poolGroup,
            m_Scene->GetInstanceCount(), kMeshes);
        ASSERT_TRUE(ordering.IsValid());
        if (read)
        {
            const auto find = [&](uint8_t cascade, uint32_t material)
            { return m_Builder->FindBatchDrawRange(kViewId, cascade, material, 0u, GPUDrawStreamBuilder::SlicePhase::A); };
            const auto colorRange = find(GPUDrawStreamBuilder::kCascadeIndexNone, 0u);
            CopyRegion(ordering, colorRange, colorRange.even, *read);
            CopyRegion(ordering, colorRange, colorRange.evenTail, *read);
            for (uint32_t cascade = 0; cascade < kCascades; ++cascade)
            {
                const auto range =
                    find(static_cast<uint8_t>(cascade), GPUDrawStreamBuilder::kSharedDepthSingleSidedSentinel);
                CopyRegion(ordering, range, range.even, *read);
                CopyRegion(ordering, range, range.evenStatic, *read);
                CopyRegion(ordering, range, range.evenDynamic, *read);
            }
        }
        m_Frame->MarkOutput(ordering);
        m_Frame->Execute();
        m_Builder->OnFrameSubmitted(*m_Frame, m_Frame->SubmissionToken());
        m_Device.WaitForIdle();
    }

    void CopyRegion(RGBuffer ordering, const GPUDrawStreamBuilder::BatchDrawRange& range,
                    const GPUDrawStreamBuilder::BatchDrawSegment& segment, std::vector<Region>& regions)
    {
        ASSERT_TRUE(segment.IsPresent()) << "region " << regions.size();
        const size_t recordBytes = static_cast<size_t>(segment.maxDrawCount) * kRecordWords * sizeof(uint32_t);
        const BufferHandle readback = m_Device.CreateReadbackBuffer(sizeof(uint32_t) + recordBytes, "RowPasses.Region");
        ASSERT_TRUE(readback.IsValid());
        regions.push_back({segment, readback});
        const RGBuffer destination = m_Frame->ImportExternalBuffer("RowPasses.Region", readback);
        m_Frame->AddPass(
            "ReadRegion", 0,
            [&](RGPassBuilder& p)
            {
                p.Read(ordering);
                p.Write(destination, RGBufferWrite::CopyDst);
            },
            [range, segment, readback, recordBytes](RGContext& ctx)
            {
                // The graph does not track the shared buffers of the builder.
                ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                    static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                    static_cast<uint64_t>(PipelineStageMask::Transfer),
                    static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                    static_cast<uint64_t>(ResourceAccessMask::TransferRead)));
                ctx.Cmd->CopyBuffer(range.countBuffer, readback, sizeof(uint32_t), segment.countByteOffset, 0);
                ctx.Cmd->CopyBuffer(range.recordBuffer, readback, recordBytes, segment.cmdByteOffset, sizeof(uint32_t));
            });
        m_Frame->MarkOutput(destination);
    }

    // The region draws `expected` records of each mesh, dense from its first slot and in mesh order, and each record
    // names its own slot.
    void ExpectRegion(const Region& region, const MeshRecords& expected)
    {
        const auto* words = static_cast<const uint32_t*>(m_Device.MapBuffer(region.readback));
        ASSERT_NE(words, nullptr);
        const uint32_t count = words[0];
        EXPECT_EQ(count, Total(expected));
        MeshRecords found{};
        uint32_t previousMesh = 0;
        const uint32_t firstSlot =
            static_cast<uint32_t>(region.segment.cmdByteOffset / (kRecordWords * sizeof(uint32_t)));
        for (uint32_t i = 0; i < std::min(count, region.segment.maxDrawCount); ++i)
        {
            const uint32_t* record = words + 1u + static_cast<size_t>(i) * kRecordWords;
            const uint32_t mesh = record[kFirstIndexWord] / kIndicesPerMesh;
            ASSERT_LT(mesh, kMeshes) << "record " << i;
            ASSERT_GE(mesh, previousMesh) << "record " << i << " is out of row order";
            ASSERT_EQ(record[kFirstInstanceWord], firstSlot + i) << "record " << i;
            previousMesh = mesh;
            ++found[mesh];
        }
        EXPECT_EQ(found, expected);
        m_Device.UnmapBuffer(region.readback);
        m_Device.DestroyBuffer(region.readback);
    }

    const std::vector<SceneInstance>      m_Instances = MakeSceneInstances();
    RecordReadDevice                      m_Device;
    bool                                  m_HasDevice = false;
    std::unique_ptr<RenderGraph::Test::FramePools>     m_Pools;
    std::unique_ptr<RGFrame>              m_Frame;
    std::unique_ptr<GPUScene>             m_Scene;
    std::unique_ptr<GPUDrawStreamBuilder> m_Builder;
    BufferHandle                          m_Visibility{};
    uint64_t                              m_FrameIndex = 0;
};
} // namespace

TEST_F(RowPassScheduleTest, EveryRegionOfAConsolidatedCallDrawsItsRecordsInRowOrder)
{
    const MeshRecords visible = CountVisible(m_Instances, [](const SceneInstance&) { return true; });
    const MeshRecords statics = CountVisible(m_Instances, [](const SceneInstance& i) { return !i.dynamic; });
    const MeshRecords dynamics = CountVisible(m_Instances, [](const SceneInstance& i) { return i.dynamic; });
    // The instances of a mesh change their level together. The tail of a row has room for a pair for each two
    // instances of the row, visible or not; an instance with no pair keeps its head record.
    MeshRecords heads{};
    MeshRecords tails{};
    for (uint32_t mesh = 0; mesh < kMeshes; ++mesh)
    {
        const uint32_t capacity = 1u + mesh % 4u;
        const uint32_t pairs = std::min(visible[mesh], capacity / 2u);
        heads[mesh] = visible[mesh] - pairs;
        tails[mesh] = 2u * pairs;
    }
    ASSERT_GT(Total(tails), 0u);
    ASSERT_GT(Total(statics), 0u);
    ASSERT_GT(Total(dynamics), 0u);

    RunFrame(kFarDistance, nullptr);
    std::vector<Region> regions;
    RunFrame(kNearDistance, &regions);
    const std::array<const MeshRecords*, 8> expected{&heads,   &tails,   &visible,  &statics,
                                                     &dynamics, &visible, &statics, &dynamics};
    ASSERT_EQ(regions.size(), expected.size());
    for (size_t r = 0; r < regions.size(); ++r)
    {
        SCOPED_TRACE(testing::Message() << "region " << r);
        ExpectRegion(regions[r], *expected[r]);
    }

    // The next BeginArenaFrame reads the counts of that frame back. A claim of a pair counts also when the tail of
    // its row had no room for it.
    const uint32_t tailClaims = 2u * Total(visible);
    RunFrame(kNearDistance, nullptr);
    const std::vector<GPUDrawStreamBuilder::ShadowArcSliceStat>& reading = m_Builder->GetShadowArcStats();
    ASSERT_EQ(reading.size(), 1u + kCascades);
    for (const GPUDrawStreamBuilder::ShadowArcSliceStat& stat : reading)
    {
        SCOPED_TRACE(testing::Message() << "cascade " << static_cast<uint32_t>(stat.cascadeIndex));
        const bool color = stat.cascadeIndex == GPUDrawStreamBuilder::kCascadeIndexNone;
        EXPECT_EQ(stat.frame, 2u);
        EXPECT_EQ(stat.passedCasters, color ? Total(heads) + tailClaims : Total(visible));
        EXPECT_EQ(stat.tailRecords, color ? tailClaims : 0u);
        EXPECT_EQ(stat.staticCasters, color ? GPUDrawStreamBuilder::kShadowSurvivorsUnknown : Total(statics));
    }
}

// The compaction reads the sums of every region, so one barrier stands after the last row sums dispatch.
TEST(RowPassRecorderTest, ABarrierStandsBetweenTheRowSumsAndTheCompaction)
{
    RenderGraph::Test::RecordStubDevice device;
    GameEngine::Tests::FrameRecordLog log;
    GameEngine::Tests::RecordingCommandList commands(device.CreateCommandList(IDevice::QueueType::Compute), &log);
    const std::array<GPUDrawStreamBuilder::SliceRegistration, 1> slices{};
    const std::array<uint32_t, 1> tailIndex{0u};
    const std::array<uint32_t, 1> classIndex{GPUDrawStreamBuilder::kNoCasterClassBlock};
    const std::array<uint32_t, 1> cursorOffset{0u};
    RowPassRecorder rowPasses{};
    rowPasses.Slices = slices;
    rowPasses.TailIndex = tailIndex;
    rowPasses.ClassIndex = classIndex;
    rowPasses.CursorOffset = cursorOffset;
    rowPasses.Tables[static_cast<size_t>(slices[0].table)] = {device.CreateDescriptorSet({}), /*rows=*/300u,
                                                              /*runs=*/1u};
    rowPasses.ClassLayout.blockRecords = 640u;

    rowPasses.Record(commands, PipelineHandle(1u), PipelineHandle(2u));

    // The head and the tail: three groups of 128 rows each, then ten groups of 64 records each.
    std::vector<uint32_t> groups;
    for (const GameEngine::Tests::RecordedDispatch& dispatch : log.Dispatches)
        groups.push_back(dispatch.X);
    EXPECT_EQ(groups, (std::vector<uint32_t>{3u, 3u, 10u, 10u}));
    ASSERT_EQ(log.BarrierBatches.size(), 1u);
    EXPECT_EQ(log.BarrierBatches[0].DispatchesBefore, 2u);
    ASSERT_EQ(log.BarrierBatches[0].Barriers.size(), 1u);
    const ResourceBarrier& barrier = log.BarrierBatches[0].Barriers[0];
    EXPECT_EQ(barrier.srcAccessMask, static_cast<uint64_t>(ResourceAccessMask::ShaderWrite));
    EXPECT_NE(barrier.dstAccessMask & static_cast<uint64_t>(ResourceAccessMask::ShaderRead), 0u);
}

// One color slice with a crossfade tail and one shadow slice that splits its casters. No two regions have an equal
// base, so a field that is missing or of another region shows.
TEST(RowPassRecorderTest, EachDispatchReadsTheConstantsOfItsRegion)
{
    RenderGraph::Test::RecordStubDevice device;
    GameEngine::Tests::FrameRecordLog log;
    GameEngine::Tests::RecordingCommandList commands(device.CreateCommandList(IDevice::QueueType::Compute), &log);
    std::array<GPUDrawStreamBuilder::SliceRegistration, 2> slices{};
    slices[1].table = GPUDrawStreamBuilder::SliceTable::Shadow;
    const std::array<uint32_t, 2> tailIndex{1u, GPUDrawStreamBuilder::kNoTailBlock};
    const std::array<uint32_t, 2> classIndex{GPUDrawStreamBuilder::kNoCasterClassBlock, 2u};
    const std::array<uint32_t, 2> cursorOffset{100u, 5000u};
    RowPassRecorder rowPasses{};
    rowPasses.Slices = slices;
    rowPasses.TailIndex = tailIndex;
    rowPasses.ClassIndex = classIndex;
    rowPasses.CursorOffset = cursorOffset;
    rowPasses.Tables[0] = {device.CreateDescriptorSet({}), /*rows=*/300u, /*runs=*/7u};
    rowPasses.Tables[1] = {device.CreateDescriptorSet({}), /*rows=*/40u, /*runs=*/3u};
    rowPasses.CallCursorBase = 1000u;
    rowPasses.HeadDrawBlock = 2u;
    rowPasses.TailStagingBlock = 4u;
    rowPasses.TailDrawBlock = 6u;
    rowPasses.StatsBase = 10u;
    rowPasses.StatsRowWords = 20u;
    rowPasses.ClassLayout = {.callRecordBase = 100'000u,
                             .blockRecords = 640u,
                             .stagingBlock = 8u,
                             .drawBlock = 14u,
                             .cursorHalfStride = 600u};

    rowPasses.Record(commands, PipelineHandle(1u), PipelineHandle(2u));

    using Constants = GPUDrawStreamBuilder::RowPassPushConstants;
    const Constants head{.recordCount = 640u, .rowCount = 300u, .cursorBase = 1100u, .countBase = 1400u,
                         .srcRecordBase = 100'000u, .dstRecordBase = 101'280u, .pairedRecords = 0u,
                         .rowSumBase = 1407u, .recordSumWord = 204u};
    const Constants tail{.recordCount = 640u, .rowCount = 300u, .cursorBase = 1700u, .countBase = 2000u,
                         .srcRecordBase = 103'200u, .dstRecordBase = 104'480u, .pairedRecords = 1u,
                         .rowSumBase = 2007u, .recordSumWord = 205u};
    const Constants casterHead{.recordCount = 640u, .rowCount = 40u, .cursorBase = 6000u, .countBase = 6040u,
                               .srcRecordBase = 100'640u, .dstRecordBase = 101'920u, .pairedRecords = 0u,
                               .rowSumBase = 6043u, .recordSumWord = 224u};
    const Constants statics{.recordCount = 640u, .rowCount = 40u, .cursorBase = 6600u, .countBase = 6640u,
                            .srcRecordBase = 107'680u, .dstRecordBase = 111'520u, .pairedRecords = 0u,
                            .rowSumBase = 6643u, .recordSumWord = 226u};
    const Constants dynamics{.recordCount = 640u, .rowCount = 40u, .cursorBase = 7200u, .countBase = 7240u,
                             .srcRecordBase = 108'320u, .dstRecordBase = 112'160u, .pairedRecords = 0u,
                             .rowSumBase = 7243u, .recordSumWord = GPUDrawStreamBuilder::kNoRecordSum};
    const std::array<const Constants*, 5> regions{&head, &tail, &casterHead, &statics, &dynamics};
    // The row sums, then the compaction, each over all regions.
    ASSERT_EQ(log.Dispatches.size(), 2u * regions.size());
    for (size_t i = 0; i < log.Dispatches.size(); ++i)
    {
        SCOPED_TRACE(testing::Message() << (i < regions.size() ? "row sums" : "compaction") << ", region "
                                        << i % regions.size());
        ExpectSameConstants(log.Dispatches[i].ReadPushConstants<Constants>(), *regions[i % regions.size()]);
    }
}

#endif // RENDERING_HAS_VULKAN
