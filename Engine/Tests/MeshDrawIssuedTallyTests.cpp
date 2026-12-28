// The issued draws of a recorded pass reach the recent mesh-draw diagnostics and the MeshDrawIssued monitors
// when the pass closes, in one hand-over: a draw takes no lock and makes no string.

#include "Core/DebugMetrics.h"
#include "Engine/Rendering/MeshDrawIssuedTally.h"
#include "Engine/Rendering/RenderServices.h"
#include "Memory/AllocationCountScope.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{

constexpr Rendering::ViewId kView = 41u;
constexpr uint32_t kSlotCount = 6u;
constexpr uint32_t kMaxDrawCount = 3u;

// The number of oldest entries the ring drops when it is full, as the readers in MaskVertexAlphaDepthTests and
// StaticCasterLayerVerifyTests expect.
constexpr size_t kDiagnosticsRingDrop = 128u;

// The latest value of the issued-draw count monitor, or 0 without monitors.
float IssuedDrawCountMonitor()
{
    float value = 0.0f;
    Debug::DebugMetrics::Get().GetLatest("Render/MeshDrawIssued/Count", value);
    return value;
}

// Closes one pass with one draw, so that the monitors exist before a counted window opens.
void WarmTheTally()
{
    MeshDrawIssuedTally warm("depth", kView);
    warm.Add(0u, 0u, kMaxDrawCount, kSlotCount);
}

TEST(MeshDrawIssuedTallyTests, APassAddsItsIssuedDrawsToTheRecentDiagnosticsAtItsClose)
{
    constexpr uint32_t kDraws = 8u;
    const RenderServices services;
    WarmTheTally();
    const size_t ringBefore = services.GetRecentMeshDrawDiagnostics().size();
    const float issuedBefore = IssuedDrawCountMonitor();

    std::optional<MeshDrawIssuedTally> tally;
    uint64_t openAllocations = 0u;
    {
        Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        tally.emplace("depth", kView);
        for (uint32_t draw = 0u; draw < kDraws; ++draw)
            tally->Add(100u + draw, 200u + draw, kMaxDrawCount, kSlotCount);
        openAllocations = allocations.Count();
    }
    EXPECT_EQ(openAllocations, 0u) << "an issued draw asked for memory";
    EXPECT_EQ(services.GetRecentMeshDrawDiagnostics().size(), ringBefore)
        << "an issued draw reached the shared ring before its pass closed";
    EXPECT_EQ(IssuedDrawCountMonitor(), issuedBefore)
        << "an issued draw pushed a monitor sample before its pass closed";

    uint64_t closeAllocations = 0u;
    {
        Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
        tally.reset();
        closeAllocations = allocations.Count();
    }
    EXPECT_EQ(closeAllocations, 0u) << "the close of a warm pass asked for memory";

    const std::vector<RenderServices::MeshDrawDiagnostic> ring = services.GetRecentMeshDrawDiagnostics();
    const size_t first = ring.size() >= ringBefore ? ringBefore : ringBefore - kDiagnosticsRingDrop;
    ASSERT_EQ(ring.size() - first, kDraws) << "the ring did not grow by the pass's draws, or drop its oldest 128";
    for (uint32_t draw = 0u; draw < kDraws; ++draw)
    {
        const RenderServices::MeshDrawDiagnostic& diagnostic = ring[first + draw];
        EXPECT_EQ(diagnostic.pass, "depth");
        EXPECT_EQ(diagnostic.reason, "issued");
        EXPECT_EQ(diagnostic.viewId, kView);
        EXPECT_EQ(diagnostic.materialIndex, 100u + draw);
        EXPECT_EQ(diagnostic.meshIndex, 200u + draw);
        EXPECT_EQ(diagnostic.maxDrawCount, kMaxDrawCount);
        EXPECT_EQ(diagnostic.slotCount, kSlotCount);
    }
#if GE_ENABLE_METRICS
    EXPECT_EQ(IssuedDrawCountMonitor(), issuedBefore + static_cast<float>(kDraws));
#endif
}

TEST(MeshDrawIssuedTallyTests, APassWithMoreDrawsThanTheRingHoldsLeavesItsNewestDrawsInOrder)
{
    constexpr uint32_t kDraws = static_cast<uint32_t>(kRecentMeshDrawDiagnosticsCapacity) + 44u;
    const RenderServices services;
    {
        MeshDrawIssuedTally tally("color", kView);
        for (uint32_t draw = 0u; draw < kDraws; ++draw)
            tally.Add(draw, draw, kMaxDrawCount, kSlotCount);
    }

    const std::vector<RenderServices::MeshDrawDiagnostic> ring = services.GetRecentMeshDrawDiagnostics();
    ASSERT_GT(ring.size(), kRecentMeshDrawDiagnosticsCapacity - kDiagnosticsRingDrop);
    ASSERT_LE(ring.size(), kRecentMeshDrawDiagnosticsCapacity);
    const uint32_t firstDraw = kDraws - static_cast<uint32_t>(ring.size());
    for (size_t entry = 0u; entry < ring.size(); ++entry)
    {
        EXPECT_EQ(ring[entry].pass, "color");
        EXPECT_EQ(ring[entry].reason, "issued");
        EXPECT_EQ(ring[entry].materialIndex, firstDraw + entry) << "entry " << entry;
    }
}

} // namespace
