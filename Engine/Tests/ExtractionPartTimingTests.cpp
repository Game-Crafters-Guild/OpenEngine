// The parts of a render extraction by name: a CPU profiler row for each, and the time of each in the extraction's
// stats. Device-gated (GTEST_SKIP without Vulkan), as the extraction harness is.

#include "ExtractionHarness.h"

#include "Components/Rendering/Light.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string_view>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Testing::ExtractionFastPath;
using TreeRow = Profiling::CpuProfiler::TreeRow;

// Steps one frame with the CPU profiler on and gives its call tree. The harness calls the extraction outside a system
// scope, so the parts are rows of depth 0.
std::vector<TreeRow> ProfileFrame(ExtractionHarness& harness)
{
    Profiling::CpuProfiler& profiler = Profiling::CpuProfiler::Get();
    profiler.SetEnabled(true);
    profiler.BeginFrame();
    EXPECT_TRUE(profiler.IsMainThread()) << "the profiler's main thread is another thread";
    harness.StepFrame();
    profiler.BeginFrame();
    std::vector<TreeRow> rows;
    profiler.CopyFrameTree(rows);
    profiler.SetEnabled(false);
    profiler.ClearFrameHistory();
    return rows;
}

// The one row `name` of a frame, at `depth`; null when the frame has none there.
const TreeRow* FindRow(const std::vector<TreeRow>& rows, std::string_view name, int depth = 0)
{
    const auto row = std::ranges::find_if(rows, [name, depth](const TreeRow& each)
                                          { return each.name == name && each.depth == depth; });
    return row == rows.end() ? nullptr : &*row;
}

// A renderer, a global volume and enough lights that their sort takes longer than one tick of the clock.
void FillWorld(ExtractionHarness& harness)
{
    constexpr int kLights = 256;
    harness.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity volume = harness.world->Create();
    volume.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    volume.Set(Components::PostProcessVolume{});
    for (int i = 0; i < kLights; ++i)
    {
        ECS::Entity light = harness.world->Create();
        light.Set(MakeTransformAt(static_cast<float>(i), 2.0f, 0.0f));
        Components::Light settings{};
        settings.Type = Components::LightType::Point;
        light.Set(settings);
    }
}

// The time that the stats give a part is inside its row, so neither names the time of another part.
void ExpectTimeInRow(double milliseconds, const std::vector<TreeRow>& rows, std::string_view name)
{
    const TreeRow* row = FindRow(rows, name);
    ASSERT_NE(row, nullptr) << name << " has no row";
    EXPECT_EQ(row->callCount, 1u) << name;
    EXPECT_GT(milliseconds, 0.0) << name << " has no time in the stats";
    EXPECT_LE(milliseconds, row->totalMs) << name << ": the stats give it more time than its row";
}

void ExpectNamedParts(const std::vector<TreeRow>& rows, const RenderExtractionStats& stats)
{
    ExpectTimeInRow(stats.VolumesMs, rows, "RenderExtraction.Volumes");
    ExpectTimeInRow(stats.ParticlesMs, rows, "RenderExtraction.Particles");
    ExpectTimeInRow(stats.LightSortMs, rows, "RenderExtraction.LightSort");
    EXPECT_NE(FindRow(rows, "RenderExtraction.Lights"), nullptr);
    EXPECT_NE(FindRow(rows, "RenderExtraction.Meshes"), nullptr);
    for (const std::string_view part : {"Particles.Join", "Particles.Prepare", "Particles.Build", "Particles.Publish"})
        EXPECT_NE(FindRow(rows, part, 1), nullptr) << part << " has no row under RenderExtraction.Particles";
}

TEST_F(ExtractionFastPathTest, AFastTickNamesItsPartsInTheProfilerAndTheStats)
{
    ExtractionHarness harness;
    ASSERT_TRUE(harness.Initialize(m_Device, true));
    FillWorld(harness);
    ASSERT_TRUE(harness.PrimeToFastPath());

    const std::vector<TreeRow> rows = ProfileFrame(harness);
    ASSERT_EQ(harness.Stats().FastFrame, 1u);
    ExpectNamedParts(rows, harness.Stats());
    ExpectTimeInRow(harness.Stats().ChangeProbesMs, rows, "RenderExtraction.ChangeProbes");
}

// A world without the dirty feed takes the full lane. It runs the change probes too, so that no old change stays queued.
TEST_F(ExtractionFastPathTest, AFullTickWithoutTheFeedNamesItsPartsAndItsChangeProbes)
{
    ExtractionHarness harness;
    ASSERT_TRUE(harness.Initialize(m_Device, false));
    FillWorld(harness);

    const std::vector<TreeRow> rows = ProfileFrame(harness);
    ASSERT_EQ(harness.Stats().FastFrame, 0u);
    ExpectNamedParts(rows, harness.Stats());
    ExpectTimeInRow(harness.Stats().ChangeProbesMs, rows, "RenderExtraction.ChangeProbes");
}
} // namespace
