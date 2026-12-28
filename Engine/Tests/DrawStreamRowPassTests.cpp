// The two row passes of a consolidated draw stream over hand-seeded cursors: draw_stream_row_sums.comp, then
// draw_stream_group_compact.comp. The run counts, the draw block and the record sum against a CPU reference, and
// the most cursor entries that one invocation reads.
//
// Skips ONLY without a Vulkan device. A missing staged shader FAILS: the same build makes it.

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

constexpr uint32_t kRecordWords = 5u; // VkDrawIndexedIndirectCommand
constexpr uint32_t kFirstInstanceWord = 4u;
constexpr uint32_t kUnwritten = 0xAAAAAAAAu;
// The region does not start at word 0 of the cursor arena, and a word past its end must stay as it was.
constexpr uint32_t kArenaGuardWords = 3u;
constexpr uint32_t kStatsWords = 7u; // GPUDrawStreamBuilder::ScatterSliceStats
constexpr uint32_t kRecordSumWord = 4u;
constexpr uint32_t kRowReadsBinding = 6u; // Includes/draw_stream_row_passes.glsl, GE_COUNT_ROW_READS

// One region of a slice as the scatter leaves it.
struct RowRegion
{
    std::vector<GPUDrawStreamBuilder::BatchTableEntry> table;
    std::vector<uint32_t> rowRun;  // {first row of the run, run index} of each row
    std::vector<uint32_t> cursors; // claims of each row; more than its capacity when the overflow tripwire fired
    uint32_t runs = 0;
    uint32_t records = 0;
    bool paired = false; // a crossfade tail

    uint32_t Rows() const { return static_cast<uint32_t>(table.size()); }
    uint32_t Live(uint32_t row) const
    {
        const uint32_t live = std::min(cursors[row], table[row].capacity);
        return paired ? live & ~1u : live;
    }
    void BeginRun() { m_RunStart = Rows(); ++runs; }
    void AddRow(uint32_t capacity, uint32_t cursor)
    {
        table.push_back({runs, Rows(), records, capacity});
        rowRun.insert(rowRun.end(), {m_RunStart, runs - 1u});
        cursors.push_back(cursor);
        records += capacity;
    }

  private:
    uint32_t m_RunStart = 0;
};

struct RowPassOutput
{
    std::vector<uint32_t> runCounts;
    std::vector<uint32_t> records;     // the draw block, kRecordWords for each slot
    std::vector<uint32_t> indirection; // the draw block
    std::vector<uint32_t> guards;      // the arena words before and after the region
    std::vector<uint32_t> cursors;     // the row cursors after the passes
    std::vector<uint32_t> stats;       // the stats row, with the record sum at kRecordSumWord
};

uint32_t StagingIndirection(uint32_t slot) { return 0x40000000u | slot; }

std::array<uint32_t, kRecordWords> StagingRecord(uint32_t slot)
{
    return {3u * slot + 3u, 1u, 7u * slot, slot ^ 0x5A5Au, slot};
}

// What the passes must write: the live records of each run in row order, packed from the run's first record slot.
RowPassOutput PackedRuns(const RowRegion& region)
{
    RowPassOutput out;
    out.runCounts.resize(region.runs, 0u);
    out.records.resize(static_cast<size_t>(region.records) * kRecordWords, kUnwritten);
    out.indirection.resize(region.records, kUnwritten);
    out.guards.resize(2u * kArenaGuardWords, kUnwritten);
    out.cursors = region.cursors;
    // The sum counts every claim, also one past the capacity of its row.
    out.stats.resize(kStatsWords, 0u);
    out.stats[kRecordSumWord] = std::accumulate(region.cursors.begin(), region.cursors.end(), 0u);
    for (uint32_t row = 0; row < region.Rows(); ++row)
    {
        const uint32_t runStart = region.rowRun[2u * row];
        uint32_t& runCount = out.runCounts[region.rowRun[2u * row + 1u]];
        for (uint32_t t = 0; t < region.Live(row); ++t, ++runCount)
        {
            const uint32_t source = region.table[row].recordOffset + t;
            const uint32_t slot = region.table[runStart].recordOffset + runCount;
            std::array<uint32_t, kRecordWords> record = StagingRecord(source);
            record[kFirstInstanceWord] = region.records + slot; // the draw block follows the staging block
            std::ranges::copy(record, out.records.begin() + static_cast<size_t>(slot) * kRecordWords);
            out.indirection[slot] = StagingIndirection(source);
        }
    }
    return out;
}

class DrawStreamRowPassTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Sums = MakePass("draw_stream_row_sums");
        m_Compact = MakePass("draw_stream_group_compact");
        ASSERT_TRUE(m_Sums.IsValid() && m_Compact.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        ReleaseBuffers();
    }

    // The staged SPIR-V of a row pass. Every variant has one layout, so the read counter is always bound.
    PipelineHandle MakePass(const std::string& name)
    {
        const std::vector<uint8_t> spirv =
            Utils::ReadFile((TestPaths::StagedRoot() / "Shaders" / (name + ".comp.spv")).string());
        EXPECT_FALSE(spirv.empty()) << name << " is not staged";
        if (spirv.empty())
            return {};
        ComputePipelineDesc desc{};
        desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(spirv);
        desc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(PassLayout()));
        desc.PushConstants.Size = sizeof(GPUDrawStreamBuilder::RowPassPushConstants);
        desc.PushConstants.StageMask = kShaderStageCompute;
        desc.DebugName = name;
        return m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(desc));
    }

    static DescriptorSetLayoutDesc PassLayout()
    {
        DescriptorSetLayoutDesc layout = GPUDrawStreamBuilder::MakeRowPassDescriptorSetLayout();
        DescriptorBinding reads = layout.bindings.back();
        reads.binding = kRowReadsBinding;
        layout.bindings.push_back(reads);
        layout.debugName = "Test.RowPasses";
        return layout;
    }

    BufferHandle MakeBuffer(std::span<const uint32_t> words, const char* name)
    {
        BufferDesc desc{};
        desc.size = words.size_bytes();
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
        desc.memoryUsage = BufferMemoryUsage::Readback; // read on the CPU after the passes
        desc.debugName = name;
        m_Buffers.push_back(m_Device->CreateBuffer(desc));
        void* mapped = m_Device->MapBuffer(m_Buffers.back());
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(mapped, words.data(), words.size_bytes());
        m_Device->UnmapBuffer(m_Buffers.back());
        return m_Buffers.back();
    }

    std::vector<uint32_t> ReadWords(BufferHandle buffer, size_t first, size_t count)
    {
        std::vector<uint32_t> words(count);
        const void* mapped = m_Device->MapBuffer(buffer);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(words.data(), static_cast<const uint32_t*>(mapped) + first, count * sizeof(uint32_t));
        m_Device->UnmapBuffer(buffer);
        return words;
    }

    void ReleaseBuffers()
    {
        for (const BufferHandle buffer : m_Buffers)
            m_Device->DestroyBuffer(buffer);
        m_Buffers.clear();
    }

    // Runs the two passes over `region` as the builder records them.
    RowPassOutput Run(const RowRegion& region)
    {
        const uint32_t rows = region.Rows();
        GPUDrawStreamBuilder::RowPassPushConstants constants{};
        constants.recordCount = region.records;
        constants.rowCount = rows;
        constants.cursorBase = kArenaGuardWords;
        constants.countBase = constants.cursorBase + rows;
        constants.dstRecordBase = region.records;
        constants.pairedRecords = region.paired ? 1u : 0u;
        constants.rowSumBase = constants.countBase + region.runs;
        constants.recordSumWord = kRecordSumWord;
        const uint32_t regionEnd = constants.rowSumBase + GPUDrawStreamBuilder::RowSumSlots(rows);

        std::vector<uint32_t> arena(regionEnd + kArenaGuardWords, 0u);
        std::fill_n(arena.begin(), kArenaGuardWords, kUnwritten);
        std::ranges::copy(region.cursors, arena.begin() + constants.cursorBase);
        std::fill(arena.begin() + regionEnd, arena.end(), kUnwritten);

        std::vector<uint32_t> records(static_cast<size_t>(region.records) * 2u * kRecordWords, kUnwritten);
        std::vector<uint32_t> indirection(static_cast<size_t>(region.records) * 2u, kUnwritten);
        // Only a claimed record has content: a hole that reaches the draw block shows as kUnwritten.
        for (uint32_t row = 0; row < rows; ++row)
        {
            for (uint32_t t = 0; t < region.Live(row); ++t)
            {
                const uint32_t slot = region.table[row].recordOffset + t;
                std::ranges::copy(StagingRecord(slot), records.begin() + static_cast<size_t>(slot) * kRecordWords);
                indirection[slot] = StagingIndirection(slot);
            }
        }

        std::vector<uint32_t> tableWords(region.table.size() * sizeof(region.table[0]) / sizeof(uint32_t));
        std::memcpy(tableWords.data(), region.table.data(), tableWords.size() * sizeof(uint32_t));

        const BufferHandle cursorBuffer = MakeBuffer(arena, "Test.Cursors");
        const BufferHandle recordBuffer = MakeBuffer(records, "Test.Records");
        const BufferHandle indirectionBuffer = MakeBuffer(indirection, "Test.Indirection");
        const std::array<uint32_t, 1> noReads{0u};
        m_SumsReads = MakeBuffer(noReads, "Test.SumsReads");
        m_CompactReads = MakeBuffer(noReads, "Test.CompactReads");
        const BufferHandle statsBuffer = MakeBuffer(std::array<uint32_t, kStatsWords>{}, "Test.Stats");
        const std::array<BufferHandle, 6> bound{MakeBuffer(tableWords, "Test.Table"),
                                                MakeBuffer(region.rowRun, "Test.RowRun"), cursorBuffer, recordBuffer,
                                                indirectionBuffer, statsBuffer};
        const std::array<size_t, 6> boundBytes{tableWords.size() * sizeof(uint32_t),
                                               region.rowRun.size() * sizeof(uint32_t), arena.size() * sizeof(uint32_t),
                                               records.size() * sizeof(uint32_t),
                                               indirection.size() * sizeof(uint32_t),
                                               kStatsWords * sizeof(uint32_t)};

        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Compute);
        commands->Begin();
        const auto dispatch = [&](PipelineHandle pipeline, BufferHandle reads, uint32_t groups)
        {
            DescriptorSetDesc setDesc{};
            setDesc.layout = PassLayout();
            setDesc.transient = true;
            const DescriptorSetHandle set = m_Device->CreateDescriptorSet(setDesc);
            for (uint32_t binding = 0; binding < bound.size(); ++binding)
                m_Device->UpdateStorageBufferBinding(set, binding, bound[binding], 0, boundBytes[binding]);
            m_Device->UpdateStorageBufferBinding(set, kRowReadsBinding, reads, 0, sizeof(uint32_t));
            commands->SetPipeline(pipeline);
            commands->BindDescriptorSet(0, set, pipeline);
            commands->SetPushConstants(constants);
            commands->Dispatch(groups, 1, 1);
        };
        constexpr uint32_t kBlock = GPUDrawStreamBuilder::kRowsPerSumBlock;
        dispatch(m_Sums, m_SumsReads, (rows + kBlock - 1u) / kBlock);
        commands->Barrier(ResourceBarrier::CreateMemoryBarrier(
            static_cast<uint64_t>(PipelineStageMask::ComputeShader),
            static_cast<uint64_t>(PipelineStageMask::ComputeShader),
            static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
            static_cast<uint64_t>(ResourceAccessMask::ShaderRead)
                | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite)));
        dispatch(m_Compact, m_CompactReads, (region.records + 63u) / 64u);
        commands->End();
        m_Device->ExecuteCommandLists({commands.get()});
        m_Device->WaitForIdle();

        RowPassOutput out;
        out.cursors = ReadWords(cursorBuffer, constants.cursorBase, rows);
        out.runCounts = ReadWords(cursorBuffer, constants.countBase, region.runs);
        out.guards = ReadWords(cursorBuffer, 0u, kArenaGuardWords);
        const std::vector<uint32_t> after = ReadWords(cursorBuffer, regionEnd, kArenaGuardWords);
        out.guards.insert(out.guards.end(), after.begin(), after.end());
        out.records = ReadWords(recordBuffer, static_cast<size_t>(region.records) * kRecordWords,
                                static_cast<size_t>(region.records) * kRecordWords);
        out.indirection = ReadWords(indirectionBuffer, region.records, region.records);
        out.stats = ReadWords(statsBuffer, 0u, kStatsWords);
        return out;
    }

    void ExpectPacked(const RowRegion& region)
    {
        const RowPassOutput expected = PackedRuns(region);
        const RowPassOutput actual = Run(region);
        ReleaseBuffers();
        EXPECT_EQ(actual.runCounts, expected.runCounts);
        // One line for a block of many thousand records.
        const auto firstDifference = [](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b)
        { return std::ranges::mismatch(a, b).in1 - a.begin(); };
        EXPECT_TRUE(actual.records == expected.records)
            << "first different word: " << firstDifference(actual.records, expected.records);
        EXPECT_TRUE(actual.indirection == expected.indirection)
            << "first different slot: " << firstDifference(actual.indirection, expected.indirection);
        EXPECT_EQ(actual.stats, expected.stats);
        EXPECT_EQ(actual.guards, expected.guards) << "a pass wrote outside the region";
        EXPECT_TRUE(actual.cursors == expected.cursors) << "a pass changed a row cursor";
    }

    SharedDeviceReleaseRetirement m_ReleaseRetirement;
    IDevice* m_Device = nullptr;
    PipelineHandle m_Sums{};
    PipelineHandle m_Compact{};
    BufferHandle m_SumsReads{};
    BufferHandle m_CompactReads{};
    std::vector<BufferHandle> m_Buffers;
};

// Rows with no live record, rows filled to the last slot and rows whose cursor passed the capacity, in runs of
// every length around the block (128 rows) and the group of blocks (16,384 rows).
RowRegion RandomRegion(std::span<const uint32_t> runRows, bool paired, uint32_t seed)
{
    std::mt19937 random(seed);
    RowRegion region;
    region.paired = paired;
    for (const uint32_t rows : runRows)
    {
        region.BeginRun();
        for (uint32_t row = 0; row < rows; ++row)
        {
            const uint32_t capacity = 1u + random() % 6u;
            const uint32_t kind = random() % 8u;
            const uint32_t cursor = kind < 3u   ? 0u
                                    : kind < 4u ? capacity + 1u + random() % 4u
                                                : random() % (capacity + 1u);
            region.AddRow(capacity, cursor);
        }
    }
    return region;
}

} // namespace

TEST_F(DrawStreamRowPassTest, EachRunIsItsLiveRecordsInRowOrder)
{
    constexpr std::array<uint32_t, 8> kShortRuns{1u, 2u, 126u, 1u, 127u, 128u, 129u, 300u};
    constexpr std::array<uint32_t, 3> kLongRuns{100u, 16384u, 4096u};
    constexpr std::array<uint32_t, 1> kOneRun{33000u};
    const std::array<std::span<const uint32_t>, 3> shapes{kShortRuns, kLongRuns, kOneRun};
    for (size_t shape = 0; shape < shapes.size(); ++shape)
    {
        for (const bool paired : {false, true})
        {
            for (uint32_t seed = 1u; seed <= 3u; ++seed)
            {
                SCOPED_TRACE(testing::Message() << "shape " << shape << " paired " << paired << " seed " << seed);
                ExpectPacked(RandomRegion(shapes[shape], paired, seed));
            }
        }
    }
}

// The claims of a full tail row stop at an even count, so the odd slot of its capacity has no record.
TEST_F(DrawStreamRowPassTest, ATailRowCountsWholePairsOnly)
{
    RowRegion region;
    region.paired = true;
    region.BeginRun();
    region.AddRow(3u, 3u);
    region.AddRow(2u, 2u);
    ExpectPacked(region);
    EXPECT_EQ(PackedRuns(region).runCounts, std::vector<uint32_t>{4u});
}

TEST_F(DrawStreamRowPassTest, ARowCountsNoClaimPastItsCapacity)
{
    RowRegion region;
    region.BeginRun();
    region.AddRow(2u, 5u);
    region.AddRow(3u, 2u);
    ExpectPacked(region);
    EXPECT_EQ(PackedRuns(region).runCounts, std::vector<uint32_t>{4u});
}

TEST_F(DrawStreamRowPassTest, ARunWithNoLiveRecordCountsZero)
{
    RowRegion region;
    for (uint32_t run = 0; run < 3u; ++run)
    {
        region.BeginRun();
        for (uint32_t row = 0; row < 200u; ++row)
            region.AddRow(2u, run == 1u ? 2u : 0u);
    }
    ExpectPacked(region);
    EXPECT_EQ(PackedRuns(region).runCounts, (std::vector<uint32_t>{0u, 400u, 0u}));
}

// The reads of the slowest invocation do not grow with the rows of the run: the compaction reads its row's cursor
// and the three sums of two rows.
TEST_F(DrawStreamRowPassTest, OneInvocationReadsAFixedNumberOfRowsOfALongRun)
{
    m_Sums = MakePass("draw_stream_row_sums_reads");
    m_Compact = MakePass("draw_stream_group_compact_reads");
    ASSERT_TRUE(m_Sums.IsValid() && m_Compact.IsValid());
    for (const uint32_t rows : {4096u, 40000u})
    {
        RowRegion region;
        region.BeginRun();
        for (uint32_t row = 0; row < rows; ++row)
            region.AddRow(1u, 1u);
        const RowPassOutput actual = Run(region);
        EXPECT_EQ(actual.runCounts, std::vector<uint32_t>{rows});
        EXPECT_EQ(ReadWords(m_SumsReads, 0u, 1u), std::vector<uint32_t>{1u}) << rows << " rows";
        EXPECT_EQ(ReadWords(m_CompactReads, 0u, 1u), std::vector<uint32_t>{7u}) << rows << " rows";
        ReleaseBuffers();
    }
}
