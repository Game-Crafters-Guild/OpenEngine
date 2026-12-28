// A frame whose declared graph equals a kept one reuses that frame's compiled plan: it does not cull,
// schedule, place queues, generate barriers or plan submissions. Counted on a device with no driver
// (RecordStubDevice), so the frames need no GPU.

#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "RGRecordStubDevice.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Tests/RenderGraph/RGTestDevice.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <vector>

using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;
using GameEngine::Rendering::RenderGraph::Test::FramePools;
using GameEngine::Rendering::RenderGraph::Test::RecordStubDevice;

namespace
{
TextureDesc ColorDesc(uint32_t width = 64)
{
    TextureDesc desc;
    desc.width = width;
    desc.height = 64;
    desc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget);
    return desc;
}

TextureDesc DepthDesc()
{
    TextureDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    desc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    return desc;
}

// The one input that a frame changes from the base frame.
enum class Change
{
    None,
    Access,       // the world pass reads the cull arguments as indirect arguments, not as storage
    Descriptor,   // the color target is wider
    QueueRequest, // the cull pass asks for the compute queue
    ViewTarget,   // the color target has another format
    ImportLayout  // the history texture arrives in another layout
};

// The handles that every frame imports: stable from frame to frame, as a scene's buffers are.
struct ExternalResources
{
    BufferHandle Instances;
    TextureHandle History;
};

ExternalResources MakeExternalResources(IDevice& device)
{
    BufferDesc instances;
    instances.size = 256;
    instances.usage = static_cast<uint32_t>(BufferUsage::Storage);
    return {device.CreateBuffer(instances), device.CreateTexture(ColorDesc())};
}

// Depth prepass -> cull (compute) -> world (reads the cull arguments and the history) -> output.
void DeclareFrame(RGFrame& frame, uint64_t frameIndex, const ExternalResources& external, Change change)
{
    frame.BeginFrame(frameIndex);
    TextureDesc colorDesc = ColorDesc(change == Change::Descriptor ? 128u : 64u);
    if (change == Change::ViewTarget)
        colorDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    const RGTexture color = frame.CreateTexture("Plan.Color", colorDesc);
    const RGTexture depth = frame.CreateTexture("Plan.Depth", DepthDesc());
    BufferDesc argsDesc;
    argsDesc.size = 64;
    argsDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::Indirect);
    const RGBuffer args = frame.CreateBuffer("Plan.Args", argsDesc);
    const RGBuffer instances = frame.ImportExternalBuffer("Plan.Instances", external.Instances, 256);
    const RGTexture history = frame.ImportExternalTexture(
        "Plan.History", external.History,
        change == Change::ImportLayout ? ResourceState::RenderTarget : ResourceState::ShaderResource,
        TextureFormat::RGBA8_UNORM);

    frame.AddPass("Plan.Depth", 0,
                  [&](RGPassBuilder& p) { p.AttachDepth(depth, {.Load = RGLoadOp::Clear, .Clear = {.Depth = 0.0f}}); },
                  [](RGContext&) {});
    frame.AddComputePass("Plan.Cull", 0,
                         [&](RGPassBuilder& p)
                         {
                             if (change == Change::QueueRequest)
                                 p.RequestAsyncCompute();
                             p.Read(instances);
                             p.Write(args);
                         },
                         [](RGContext&) {});
    frame.AddPass("Plan.World", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(args, change == Change::Access ? RGBufferRead::Indirect : RGBufferRead::Storage);
                      p.Read(history);
                      p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
                      p.AttachDepth(depth, {.Load = RGLoadOp::Load}, RGDepthAccess::ReadOnly);
                  },
                  [](RGContext&) {});
    frame.MarkOutput(color);
}

// Declares and executes one frame; returns 1 when it compiled a plan, 0 when it reused one.
uint32_t ExecuteFrame(RGFrame& frame, uint64_t frameIndex, const ExternalResources& external,
                      Change change = Change::None)
{
    DeclareFrame(frame, frameIndex, external, change);
    frame.Execute();
    EXPECT_EQ(frame.Stats().CompiledPlans + frame.Stats().PlanReuses, 1u) << "frame " << frameIndex;
    return frame.Stats().CompiledPlans;
}

// A graph whose one transient is `width` texels wide: frames of different widths are different graphs.
uint32_t ExecuteWidthFrame(RGFrame& frame, uint64_t frameIndex, uint32_t width)
{
    frame.BeginFrame(frameIndex);
    const RGTexture color = frame.CreateTexture("Plan.Width", ColorDesc(width));
    frame.AddPass("Plan.Draw", 0, [&](RGPassBuilder& p) { p.AttachColor(0, color, {.Load = RGLoadOp::Clear}); },
                  [](RGContext&) {});
    frame.MarkOutput(color);
    frame.Execute();
    return frame.Stats().CompiledPlans;
}

using QueueMap = uint8_t[kQueueCount];

// Compiles the declared graph under `map` and keeps its plan, as RGFrame::Execute does on a miss.
void CompileAndKeep(RGGraph& graph, const QueueMap& map)
{
    graph.Compile();
    graph.Schedule();
    graph.PlaceQueues(map);
    graph.GenerateBarriers(map);
    graph.PlanSubmissions(map);
    graph.KeepCompiledPlan(map);
}

// An input that the compile reads, which a graph-level frame changes from the base graph.
enum class CompileInput
{
    None,
    PreventCull,       // the side pass survives the cull
    OrderingEdge,      // the depth pass schedules after the cull pass
    ExportLayout,      // the color target leaves the frame in ShaderReadOnly
    ExternalSink,      // the side target is a sink
    DiscardedPass,     // the side pass's declarations are discarded
    Phase,             // the depth pass is in another phase
    Queue,             // the cull pass is declared on the graphics queue
    AccessRange,       // the world pass samples mip 0 of the history only
    WritesEveryPixel,  // the world pass replaces every pixel of the color target
    Kind,              // the instances are a texture
    MipLevels,         // the history has one more mip
    ArrayLayers,       // the history has two layers
    SampledInGeneral,  // the history is sampled in the General layout
    Imported,          // the instances are imported (in Undefined), not only a sink
    QueueMap           // the frame runs under the collapsed queue map
};

constexpr QueueMap kCollapsedQueueMap = {0, 0, 0};

const QueueMap& QueueMapOf(CompileInput input)
{
    return input == CompileInput::QueueMap ? kCollapsedQueueMap : RGGraph::kIdentityQueueMap;
}

// Depth -> cull (compute: reads the instances, writes the arguments) -> world (reads the arguments, the
// depth and the imported history, writes the color sink). The side pass reaches no sink: it is culled.
void DeclareGraph(RGGraph& graph, CompileInput input)
{
    graph.BeginFrame();
    RGResourceDesc texture;
    texture.Kind = RGResourceKind::Texture;
    RGResourceDesc buffer;
    buffer.Kind = RGResourceKind::Buffer;
    RGResourceDesc instancesDesc = buffer;
    if (input == CompileInput::Kind)
        instancesDesc.Kind = RGResourceKind::Texture;
    RGResourceDesc historyDesc = texture;
    historyDesc.MipLevels = input == CompileInput::MipLevels ? 3u : 2u;
    historyDesc.ArrayLayers = input == CompileInput::ArrayLayers ? 2u : 1u;
    historyDesc.SampledInGeneralLayout = input == CompileInput::SampledInGeneral;

    const RGResourceId depth = graph.CreateResource(texture);
    const RGResourceId instances = graph.CreateResource(instancesDesc);
    const RGResourceId args = graph.CreateResource(buffer);
    const RGResourceId history = graph.CreateResource(historyDesc);
    const RGResourceId side = graph.CreateResource(texture);
    const RGResourceId color = graph.CreateResource(texture);
    if (input == CompileInput::Imported)
        graph.MarkImported(instances, RGImageLayout::Undefined);
    else
        graph.MarkExternal(instances);
    graph.MarkImported(history, RGImageLayout::ShaderReadOnly);
    graph.MarkExternal(color);
    if (input == CompileInput::ExternalSink)
        graph.MarkExternal(side);
    if (input == CompileInput::ExportLayout)
        graph.SetExportLayout(color, RGImageLayout::ShaderReadOnly);

    const RGPassId depthPass = graph.AddPass({"Inputs.Depth", input == CompileInput::Phase ? 1 : 0});
    graph.Write(depthPass, depth, RGAccess::DepthWrite);
    const RGPassId cull =
        graph.AddPass({"Inputs.Cull", 0, input == CompileInput::Queue ? RGQueue::Graphics : RGQueue::Compute});
    graph.Read(cull, instances, RGAccess::StorageRead);
    graph.Write(cull, args, RGAccess::StorageWrite);
    const RGPassId sidePass = graph.AddPass({"Inputs.Side"});
    graph.Write(sidePass, side, RGAccess::ColorAttachment);
    if (input == CompileInput::PreventCull)
        graph.PreventCulling(sidePass);
    if (input == CompileInput::DiscardedPass)
        graph.DiscardPassDeclarations(sidePass);
    const RGPassId world = graph.AddPass({"Inputs.World"});
    graph.Read(world, args, RGAccess::IndirectRead);
    graph.Read(world, depth, RGAccess::DepthRead);
    graph.Read(world, history, RGAccess::Sampled,
               input == CompileInput::AccessRange ? RGRange{0, 1, 0, kRemaining} : RGRange::All());
    if (input == CompileInput::WritesEveryPixel)
        graph.WriteEveryPixel(world, color);
    else
        graph.Write(world, color, RGAccess::ColorAttachment);
    if (input == CompileInput::OrderingEdge)
        graph.AddOrderingEdge(cull, depthPass);
}
} // namespace

// Eight frames with one declaration compile one plan; the seven after the first reuse it.
TEST(RGCompiledPlan, EqualFramesCompileOnePlan)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const ExternalResources external = MakeExternalResources(device);

    uint32_t compiled = 0;
    for (uint64_t frameIndex = 0; frameIndex < 8; ++frameIndex)
        compiled += ExecuteFrame(frame, frameIndex, external);
    EXPECT_EQ(compiled, 1u);
    EXPECT_EQ(frame.Stats().ScheduleMs, 0.0) << "a reused plan is not scheduled";
    EXPECT_EQ(frame.Stats().GenerateBarriersMs, 0.0) << "a reused plan generates no barriers";
}

// The witness compiles every reused frame again (SetPlanWitnessEveryFrame) and finds no difference when
// the declarations are equal, with the cull pass on the compute queue.
TEST(RGCompiledPlan, WitnessFramesOfEqualDeclarationsFindNoDifference)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    frame.SetPlanWitnessEveryFrame(true);
    const ExternalResources external = MakeExternalResources(device);

    uint32_t compiled = 0;
    for (uint64_t frameIndex = 0; frameIndex < 4; ++frameIndex)
        compiled += ExecuteFrame(frame, frameIndex, external, Change::QueueRequest);
    EXPECT_EQ(compiled, 1u) << "a witness frame counts as a reuse";
}

// Warm frames that reuse their plan ask for no memory in Execute, on any thread. The 100 counted
// frames hold a DebugFast witness frame, which compiles into the kept capacity as well.
TEST(RGCompiledPlan, WarmReusedFramesAllocateNothingInExecute)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    const ExternalResources external = MakeExternalResources(device);

    constexpr uint64_t kWarmFrames = 8;
    constexpr uint64_t kCountedFrames = 100;
    static_assert(kWarmFrames + kCountedFrames > WitnessSchedule::kInterval);
    for (uint64_t frameIndex = 0; frameIndex < kWarmFrames; ++frameIndex)
        (void)ExecuteFrame(frame, frameIndex, external, Change::QueueRequest);
    uint64_t allocations = 0;
    uint32_t compiled = 0;
    for (uint64_t frameIndex = kWarmFrames; frameIndex < kWarmFrames + kCountedFrames; ++frameIndex)
    {
        DeclareFrame(frame, frameIndex, external, Change::QueueRequest);
        const GameEngine::Memory::AllocationCountScope window(GameEngine::Memory::CountWindow::Process);
        frame.Execute();
        allocations += window.Count();
        compiled += frame.Stats().CompiledPlans;
    }
    RecordProperty("executeAllocs", static_cast<int>(allocations));
    EXPECT_EQ(compiled, 0u) << "a warm frame compiled its plan";
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(allocations, 0u) << "Execute of " << kCountedFrames << " warm frames that reuse their plan";
}

// Each declared input of the compile changes the plan: a frame that changes one compiles again, and the
// base frame after it reuses the base plan, which the cache still holds.
TEST(RGCompiledPlan, EachDeclaredInputCompilesAgain)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const ExternalResources external = MakeExternalResources(device);

    uint64_t frameIndex = 0;
    ASSERT_EQ(ExecuteFrame(frame, frameIndex++, external), 1u);
    ASSERT_EQ(ExecuteFrame(frame, frameIndex++, external), 0u);
    for (const Change change : {Change::Access, Change::Descriptor, Change::QueueRequest, Change::ViewTarget,
                                Change::ImportLayout})
    {
        EXPECT_EQ(ExecuteFrame(frame, frameIndex++, external, change), 1u)
            << "change " << static_cast<int>(change) << " reused the base plan";
        EXPECT_EQ(ExecuteFrame(frame, frameIndex++, external), 0u)
            << "the base frame after change " << static_cast<int>(change) << " compiled again";
    }
}

// Each other input that the compile reads, on the graph: a frame that changes one misses the kept base
// plan and keeps its own, and the base frame after it reuses the base plan.
TEST(RGCompiledPlan, EachCompileInputOfTheGraphMissesTheKeptPlan)
{
    struct Row
    {
        CompileInput Input;
        const char* Name;
    };
    constexpr Row kRows[] = {
        {CompileInput::PreventCull, "PreventCull"},
        {CompileInput::OrderingEdge, "an ordering edge"},
        {CompileInput::ExportLayout, "the export layout"},
        {CompileInput::ExternalSink, "an external sink"},
        {CompileInput::DiscardedPass, "DiscardPassDeclarations"},
        {CompileInput::Phase, "Phase"},
        {CompileInput::Queue, "Queue"},
        {CompileInput::AccessRange, "the access range"},
        {CompileInput::WritesEveryPixel, "WritesEveryPixel"},
        {CompileInput::Kind, "Kind"},
        {CompileInput::MipLevels, "MipLevels"},
        {CompileInput::ArrayLayers, "ArrayLayers"},
        {CompileInput::SampledInGeneral, "SampledInGeneralLayout"},
        {CompileInput::Imported, "the import flag"},
        {CompileInput::QueueMap, "the queue map"},
    };
    RGGraph graph;
    DeclareGraph(graph, CompileInput::None);
    CompileAndKeep(graph, RGGraph::kIdentityQueueMap);
    DeclareGraph(graph, CompileInput::None);
    ASSERT_TRUE(graph.ReuseCompiledPlan(RGGraph::kIdentityQueueMap)) << "the base frame missed its own plan";

    for (const Row& row : kRows)
    {
        DeclareGraph(graph, row.Input);
        const bool reused = graph.ReuseCompiledPlan(QueueMapOf(row.Input));
        EXPECT_FALSE(reused) << "a change of " << row.Name << " reused the base plan";
        if (!reused)
            CompileAndKeep(graph, QueueMapOf(row.Input));
        DeclareGraph(graph, CompileInput::None);
        EXPECT_TRUE(graph.ReuseCompiledPlan(RGGraph::kIdentityQueueMap))
            << "the base frame after a change of " << row.Name << " missed the base plan";
    }
}

// Nine graphs in turn: the cache keeps kKeptPlanCount plans and forgets the least recently used one.
TEST(RGCompiledPlan, NineGraphsInTurnKeepEightAndEvictTheOldest)
{
    static_assert(RGGraph::kKeptPlanCount == 8);
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    auto widthOf = [](uint32_t graph) { return 16u * (graph + 1u); };

    uint64_t frameIndex = 0;
    for (uint32_t graph = 0; graph < 9; ++graph)
        ASSERT_EQ(ExecuteWidthFrame(frame, frameIndex++, widthOf(graph)), 1u) << "graph " << graph;
    // Graph 0 was the oldest when graph 8 came: it is gone, graphs 1 to 8 are kept.
    for (uint32_t graph = 8; graph >= 2; --graph)
        EXPECT_EQ(ExecuteWidthFrame(frame, frameIndex++, widthOf(graph)), 0u) << "graph " << graph << " was evicted";
    EXPECT_EQ(ExecuteWidthFrame(frame, frameIndex++, widthOf(0)), 1u) << "graph 0 was kept beyond the bound";
    // Graph 0 took the place of the least recently used plan, graph 1's.
    EXPECT_EQ(ExecuteWidthFrame(frame, frameIndex++, widthOf(1)), 1u) << "graph 1 was not the one evicted";
    EXPECT_EQ(ExecuteWidthFrame(frame, frameIndex++, widthOf(0)), 0u);
}

// A device rebuild and the retirement boundary of a module reload drop every kept plan.
TEST(RGCompiledPlan, DeviceRebuildAndRetirementDropEveryPlan)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const ExternalResources external = MakeExternalResources(device);

    uint64_t frameIndex = 0;
    ASSERT_EQ(ExecuteFrame(frame, frameIndex++, external), 1u);
    ASSERT_EQ(ExecuteFrame(frame, frameIndex++, external), 0u);
    device.RebuildGeneration = 1;
    EXPECT_EQ(ExecuteFrame(frame, frameIndex++, external), 1u) << "a plan survived the device rebuild";
    ASSERT_EQ(ExecuteFrame(frame, frameIndex++, external), 0u);
    frame.DiscardRecordedPasses();
    EXPECT_EQ(ExecuteFrame(frame, frameIndex++, external), 1u) << "a plan survived the retirement boundary";
}

// A change of the queue map compiles again: the map decides the queue placement and the submissions.
TEST(RGCompiledPlan, AQueueMapChangeCompilesAgain)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const ExternalResources external = MakeExternalResources(device);

    uint64_t frameIndex = 0;
    ASSERT_EQ(ExecuteFrame(frame, frameIndex++, external, Change::QueueRequest), 1u);
    ASSERT_EQ(ExecuteFrame(frame, frameIndex++, external, Change::QueueRequest), 0u);
    const size_t collapsedSubmissions = frame.Graph().Submissions().size();
    ASSERT_EQ(collapsedSubmissions, 1u);
    const uint64_t reader = frame.Graph().Submissions()[0].SignalValue;
    ASSERT_GT(reader, 0u);
    frame.SetPhysicalQueueMap(RGFrame::kSingleQueueMap);
    EXPECT_EQ(device.LastTimelineWait, 0u) << "the map did not change";
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    EXPECT_EQ(device.LastTimelineWait, reader) << "compute can now reuse Plan.Args from the graphics queue";
    EXPECT_EQ(ExecuteFrame(frame, frameIndex++, external, Change::QueueRequest), 1u);
    EXPECT_GT(frame.Graph().Submissions().size(), collapsedSubmissions) << "the cull pass did not move to compute";
}

// The kept plans hold CPU arrays only, up to kKeptPlanByteCap: above it, the least recently used
// plans free their storage. Each graph here declares 30000 buffers, so a few plans pass the cap.
namespace
{
void DeclareLargePlan(RGGraph& graph, uint32_t graphIndex)
{
    // Keep enough buffer records to force eviction. Small passes limit the pairs
    // checked by barrier generation.
    constexpr uint32_t kBuffers = 30000;
    constexpr uint32_t kBuffersPerPass = 100;
    graph.BeginFrame();
    RGResourceDesc buffer;
    buffer.Kind = RGResourceKind::Buffer;
    buffer.SizeBytes = 16u + graphIndex;
    RGPassId pass = kInvalidId;
    for (uint32_t b = 0; b < kBuffers; ++b)
    {
        if (b % kBuffersPerPass == 0)
            pass = graph.AddPass({"Cap.Write"});
        const RGResourceId id = graph.CreateResource(buffer);
        graph.MarkExternal(id);
        graph.Write(pass, id, RGAccess::StorageWrite);
    }
}
} // namespace

TEST(RGCompiledPlan, KeptPlansStayUnderTheByteCap)
{
    RGGraph graph;
    DeclareLargePlan(graph, 0);
    CompileAndKeep(graph, RGGraph::kIdentityQueueMap);
    const size_t onePlan = graph.RetainedPlanBytes();
    ASSERT_GT(onePlan * RGGraph::kKeptPlanCount, RGGraph::kKeptPlanByteCap) << "the plans are too small to pass the cap";
    for (uint32_t graphIndex = 1; graphIndex < RGGraph::kKeptPlanCount; ++graphIndex)
    {
        DeclareLargePlan(graph, graphIndex);
        ASSERT_FALSE(graph.ReuseCompiledPlan(RGGraph::kIdentityQueueMap));
        CompileAndKeep(graph, RGGraph::kIdentityQueueMap);
        EXPECT_LE(graph.RetainedPlanBytes(), RGGraph::kKeptPlanByteCap) << "after graph " << graphIndex;
    }
    DeclareLargePlan(graph, RGGraph::kKeptPlanCount - 1);
    EXPECT_TRUE(graph.ReuseCompiledPlan(RGGraph::kIdentityQueueMap)) << "the newest plan was freed";
    DeclareLargePlan(graph, 0);
    EXPECT_FALSE(graph.ReuseCompiledPlan(RGGraph::kIdentityQueueMap)) << "the oldest plan was kept above the cap";
}

// A kept plan holds no pool entry: when a view stops rendering, its pool textures and transients age
// out at the usual age while the plan of the frames that drew it is still kept.
TEST(RGCompiledPlan, AKeptPlanPinsNoPoolEntry)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    auto declareView = [&](const char* colorName, const char* scratchName, uint32_t width)
    {
        const RGTexture color = frame.ImportPersistentTexture(colorName, ColorDesc(width));
        const RGTexture scratch = frame.CreateTexture(scratchName, ColorDesc(width));
        frame.AddPass(scratchName, 0, [&](RGPassBuilder& p) { p.AttachColor(0, scratch, {.Load = RGLoadOp::Clear}); },
                      [](RGContext&) {});
        frame.AddPass(colorName, 0,
                      [&](RGPassBuilder& p)
                      {
                          p.Read(scratch);
                          p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
                      },
                      [](RGContext&) {});
        frame.MarkOutput(color);
    };

    uint64_t frameIndex = 0;
    for (; frameIndex < 4; ++frameIndex)
    {
        frame.BeginFrame(frameIndex);
        declareView("ViewA.Color", "ViewA.Scratch", 64);
        declareView("ViewB.Color", "ViewB.Scratch", 128);
        frame.Execute();
    }
    ASSERT_EQ(frame.Stats().PlanReuses, 1u);
    ASSERT_EQ(pools.Persistent.Size(), 2u);
    ASSERT_EQ(pools.Transient.TexturePoolSize(), 2u);
    const uint64_t bothViewsBytes = frame.Stats().RetainedPlanBytes;

    // View B stops rendering.
    const uint64_t lastFrame = frameIndex + RGFrame::kPersistentMaxIdleFrames + device.GetFramesInFlight() + 2;
    for (; frameIndex < lastFrame; ++frameIndex)
    {
        frame.BeginFrame(frameIndex);
        declareView("ViewA.Color", "ViewA.Scratch", 64);
        frame.Execute();
    }
    EXPECT_EQ(pools.Persistent.Size(), 1u) << "view B's pool texture did not age out";
    EXPECT_EQ(pools.Transient.TexturePoolSize(), 1u) << "view B's transient did not age out";
    EXPECT_GT(frame.Stats().RetainedPlanBytes, bothViewsBytes) << "the plan that draws both views was freed";
}

// A transfer requirement is not part of the plan: stated on a frame that reuses its plan, it still
// reaches the realized transient of that frame.
TEST(RGCompiledPlan, ATransferRequirementOnAReusedFrameReachesTheTransient)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    auto drawnOutput = [&](uint64_t frameIndex, bool required)
    {
        frame.BeginFrame(frameIndex);
        const RGTexture output = frame.CreateTexture("Plan.Output", ColorDesc());
        frame.AddPass("Plan.Draw", 0, [&](RGPassBuilder& p) { p.AttachColor(0, output); }, [](RGContext&) {});
        frame.MarkOutput(output);
        if (required)
            frame.RequireTransferUsage(output, TextureUsage::TransferSrc);
        frame.Execute();
    };

    drawnOutput(0, false);
    drawnOutput(1, false);
    ASSERT_EQ(frame.Stats().PlanReuses, 1u);
    const uint64_t allocs = pools.Transient.Allocs();
    drawnOutput(2, true);
    ASSERT_EQ(frame.Stats().PlanReuses, 1u) << "the requirement is not part of the declaration";
    EXPECT_EQ(pools.Transient.Allocs(), allocs + 1u) << "the required usage is not part of the realized desc";
}

// A transfer requirement stated on a frame that reuses its plan widens a pool import for the next
// frame, with no change to any pass.
TEST(RGCompiledPlan, ATransferRequirementOnAReusedFrameWidensAPoolImport)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    auto drawnOutput = [&](uint64_t frameIndex, bool required)
    {
        frame.BeginFrame(frameIndex);
        const RGTexture output = frame.ImportPersistentTexture("Plan.Output", ColorDesc());
        const TextureHandle physical = frame.PhysicalTexture(output);
        frame.AddPass("Plan.Draw", 0, [&](RGPassBuilder& p) { p.AttachColor(0, output); }, [](RGContext&) {});
        frame.MarkOutput(output);
        if (required)
            frame.RequireTransferUsage(output, TextureUsage::TransferSrc);
        frame.Execute();
        return physical;
    };

    // The first frames differ in the import's layout: new (Undefined), then the attachment's.
    uint64_t frameIndex = 0;
    for (; frameIndex < 3; ++frameIndex)
        (void)drawnOutput(frameIndex, false);
    const TextureHandle before = drawnOutput(frameIndex++, true);
    ASSERT_EQ(frame.Stats().PlanReuses, 1u) << "the frame that states the requirement does not reuse its plan";
    const TextureHandle widened = drawnOutput(frameIndex++, true);
    EXPECT_NE(widened, before) << "the requirement of a reused frame does not reach the next frame's physical";
    EXPECT_EQ(pools.Persistent.DeferredCount(), 1u);
}

// A reused frame is a submitted frame; a frame whose every pass is culled is not, also when it repeats.
TEST(RGCompiledPlan, AReusedFrameCountsAsSubmittedAndAnAllCulledFrameDoesNot)
{
    RecordStubDevice device;
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const ExternalResources external = MakeExternalResources(device);

    ExecuteFrame(frame, 0, external);
    ASSERT_EQ(ExecuteFrame(frame, 1, external), 0u);
    EXPECT_EQ(frame.SubmittedFrameCount(), 2u);
    for (uint64_t frameIndex = 2; frameIndex < 4; ++frameIndex)
    {
        frame.BeginFrame(frameIndex);
        const RGTexture orphan = frame.CreateTexture("Plan.Orphan", ColorDesc());
        frame.AddPass("Plan.Orphan", 0, [&](RGPassBuilder& p) { p.AttachColor(0, orphan); }, [](RGContext&) {});
        frame.Execute();
    }
    EXPECT_EQ(frame.SubmittedFrameCount(), 2u);
}

// The DebugFast witness compares a full compile with the plan that the declaration matched. A compile
// that reads an input the declaration does not hold (here: another queue map than the kept plan's)
// differs, and the witness names the first pass whose plan differs.
TEST(RGCompiledPlan, TheWitnessNamesTheFirstPassThatDiffers)
{
    RGGraph graph;
    RGPassId computePass = kInvalidId;
    auto declare = [&]()
    {
        graph.BeginFrame();
        RGResourceDesc texture;
        texture.Kind = RGResourceKind::Texture;
        const RGResourceId shadow = graph.CreateResource(texture);
        const RGResourceId color = graph.CreateResource(texture);
        RGResourceDesc buffer;
        buffer.Kind = RGResourceKind::Buffer;
        const RGResourceId args = graph.CreateResource(buffer);
        graph.MarkExternal(shadow);
        graph.MarkExternal(color);
        computePass = graph.AddPass({"Witness.Cull", 0, RGQueue::Compute});
        graph.RequestAsyncCompute(computePass);
        graph.Write(computePass, args, RGAccess::StorageWrite);
        const RGPassId beside = graph.AddPass({"Witness.Beside"});
        graph.Write(beside, shadow, RGAccess::DepthWrite);
        const RGPassId world = graph.AddPass({"Witness.World"});
        graph.Read(world, args, RGAccess::IndirectRead);
        graph.Read(world, shadow, RGAccess::Sampled);
        graph.Write(world, color, RGAccess::ColorAttachment);
    };
    auto compile = [&](const uint8_t (&map)[kQueueCount])
    {
        graph.Compile();
        graph.Schedule();
        graph.PlaceQueues(map);
        graph.GenerateBarriers(map);
        graph.PlanSubmissions(map);
    };

    declare();
    compile(RGGraph::kIdentityQueueMap);
    ASSERT_EQ(graph.PassExecutionQueue(computePass), RGQueue::Compute) << "the seeded difference needs async compute";
    graph.KeepCompiledPlan(RGGraph::kIdentityQueueMap);
    std::vector<uint32_t> keptSubmissions;
    for (RGPassId p = 0; p < graph.PassCount(); ++p)
        keptSubmissions.push_back(graph.PassSubmission(p));

    declare();
    ASSERT_TRUE(graph.ReuseCompiledPlan(RGGraph::kIdentityQueueMap));
    compile(RGGraph::kIdentityQueueMap);
    EXPECT_FALSE(graph.FirstPassDifferingFromMatchedPlan().has_value()) << "an equal compile is not a difference";

    constexpr uint8_t kCollapsed[kQueueCount] = {0, 0, 0};
    declare();
    ASSERT_TRUE(graph.ReuseCompiledPlan(RGGraph::kIdentityQueueMap));
    compile(kCollapsed);
    // One submission takes every pass under the collapsed map: the first pass that moves is the first difference.
    RGPassId firstMoved = kInvalidId;
    for (RGPassId p = 0; p < graph.PassCount() && firstMoved == kInvalidId; ++p)
        if (graph.PassSubmission(p) != keptSubmissions[p])
            firstMoved = p;
    ASSERT_NE(firstMoved, kInvalidId) << "the collapsed map moved no pass to another submission";
    const std::optional<RGPassId> differing = graph.FirstPassDifferingFromMatchedPlan();
    ASSERT_TRUE(differing.has_value()) << "the witness missed a compile that differs from the kept plan";
    EXPECT_EQ(*differing, firstMoved) << "the witness names "
                                      << (*differing != kInvalidId ? graph.PassName(*differing) : "no pass");
}
