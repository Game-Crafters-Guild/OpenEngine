// A pass that is idle this frame (RGPassBuilder::Idle) stays in the frame's plan and records only its barriers,
// and the step clock that a spread bake declares its idle passes by (RGSpreadBake). Counted on a device with no
// driver (RecordStubDevice), so the frames need no GPU.

#include "RGRecordStubDevice.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGSpreadBake.h"
#include "Tests/RenderGraph/RGTestDevice.h"

#include <gtest/gtest.h>

#include <cstdint>

using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;
using GameEngine::Rendering::RenderGraph::Test::FramePools;
using GameEngine::Rendering::RenderGraph::Test::RecordStubDevice;

namespace
{
// The texture that the draw clears and the read samples, and the buffer that the read writes: stable from frame
// to frame, as a bake's cubes are.
struct BakeTargets
{
    TextureHandle Target;
    BufferHandle Output;
};

BakeTargets MakeBakeTargets(IDevice& device)
{
    TextureDesc target;
    target.width = 64;
    target.height = 64;
    target.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    target.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget);
    BufferDesc output;
    output.size = 256;
    output.usage = static_cast<uint32_t>(BufferUsage::Storage);
    return {device.CreateTexture(target), device.CreateBuffer(output)};
}

// What one frame recorded.
struct IdleFrame
{
    uint32_t CompiledPlans = 0;
    uint32_t IdlePasses = 0;
    uint32_t RenderPasses = 0;
    uint32_t Barriers = 0;
    uint32_t BarrierBatches = 0;
    uint32_t Clears = 0;
    bool DrawRan = false;
};

// The draw clears the imported target; the read samples it and writes the output. The draw is idle when
// `drawIdle` is set.
IdleFrame RunFrame(RecordStubDevice& device, RGFrame& frame, uint64_t frameIndex, const BakeTargets& targets,
                   bool drawIdle)
{
    frame.BeginFrame(frameIndex);
    const RGTexture target = frame.ImportExternalTexture("Idle.Target", targets.Target, ResourceState::ShaderResource,
                                                         TextureFormat::RGBA8_UNORM);
    const RGBuffer output = frame.ImportExternalBuffer("Idle.Output", targets.Output, 256);
    bool drawRan = false;
    frame.AddPass("Idle.Draw", 0,
                  [&](RGPassBuilder& p)
                  {
                      if (drawIdle)
                          p.Idle();
                      p.AttachColor(0, target, {.Load = RGLoadOp::Clear});
                      p.PreventCulling();
                  },
                  [ran = &drawRan](RGContext&) { *ran = true; });
    frame.AddComputePass("Idle.Read", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.Read(target);
                             p.Write(output);
                         },
                         [](RGContext&) {});
    frame.MarkOutput(output);
    frame.MarkOutput(target, RGImageLayout::ShaderReadOnly);
    const uint32_t clearsBefore = device.ClearsRecorded.load();
    frame.Execute();
    IdleFrame out;
    out.CompiledPlans = frame.Stats().CompiledPlans;
    out.IdlePasses = frame.Stats().IdlePasses;
    out.RenderPasses = frame.Stats().RenderPassesBegun;
    out.Barriers = frame.Stats().BarriersEmitted;
    out.BarrierBatches = frame.Stats().BarrierBatchesEmitted;
    out.Clears = device.ClearsRecorded.load() - clearsBefore;
    out.DrawRan = drawRan;
    return out;
}
} // namespace

// Idle is not in the declaration key: frames that make the draw due and idle in turn compile one plan.
TEST(RGIdlePass, AGraphWithAPassIdleAndThenDueCompilesOnePlan)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const BakeTargets targets = MakeBakeTargets(device);

    uint32_t compiled = 0;
    uint32_t idleFrames = 0;
    for (uint64_t frameIndex = 0; frameIndex < 8; ++frameIndex)
    {
        const bool idle = frameIndex % 2 == 1;
        const IdleFrame recorded = RunFrame(device, frame, frameIndex, targets, idle);
        compiled += recorded.CompiledPlans;
        idleFrames += recorded.IdlePasses;
        EXPECT_EQ(recorded.DrawRan, !idle) << "frame " << frameIndex;
    }
    EXPECT_EQ(idleFrames, 4u) << "the draw was not idle in every second frame; the check is void";
    EXPECT_EQ(compiled, 1u) << "an idle pass declares another graph";
}

// An idle graphics pass with a clear records the barriers of the plan, and no render pass, no clear and no
// closure. Its barriers are the barriers of the same pass when it is due, so the read after it sees the target in
// the layout the plan says.
TEST(RGIdlePass, AnIdleGraphicsPassWithAClearRecordsItsBarriersAndNoRenderPass)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const BakeTargets targets = MakeBakeTargets(device);

    const IdleFrame due = RunFrame(device, frame, 0, targets, false);
    const IdleFrame idle = RunFrame(device, frame, 1, targets, true);

    ASSERT_EQ(due.RenderPasses, 1u) << "the due draw began no render pass; the check is void";
    ASSERT_EQ(due.Clears, 1u) << "the due draw recorded no clear; the check is void";
    ASSERT_GT(due.Barriers, 0u) << "the frame records no barrier; the check is void";
    EXPECT_EQ(idle.IdlePasses, 1u);
    EXPECT_EQ(idle.RenderPasses, 0u) << "an idle pass began its render pass";
    EXPECT_EQ(idle.Clears, 0u) << "an idle pass cleared its target";
    EXPECT_FALSE(idle.DrawRan) << "an idle pass ran its closure";
    EXPECT_EQ(idle.Barriers, due.Barriers) << "an idle pass dropped barriers of the plan";
    EXPECT_EQ(idle.BarrierBatches, due.BarrierBatches);
}

// The clock runs its steps one a frame and then rests with no step due. A bake that starts again runs step 0 first.
TEST(RGIdlePass, TheSpreadBakeClockStepsRestsAndStartsAgain)
{
    constexpr uint32_t kSteps = 3;
    RGSpreadBake clock;
    EXPECT_FALSE(clock.IsBaking()) << "a new clock bakes";

    clock.Start(kSteps);
    for (uint32_t step = 0; step < kSteps; ++step)
    {
        ASSERT_TRUE(clock.IsBaking()) << "step " << step;
        for (uint32_t other = 0; other < kSteps; ++other)
            EXPECT_EQ(clock.IsDue(other), other == step) << "step " << step << ", asked " << other;
        clock.EndFrame();
    }
    clock.EndFrame();
    EXPECT_FALSE(clock.IsBaking()) << "the clock runs past its last step";
    for (uint32_t step = 0; step < kSteps; ++step)
        EXPECT_FALSE(clock.IsDue(step)) << "step " << step << " is due at rest";

    clock.Start(kSteps);
    EXPECT_TRUE(clock.IsDue(0)) << "a bake that starts again does not run step 0";
}
