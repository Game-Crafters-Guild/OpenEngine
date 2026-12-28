// The material system's compile tasks report to the scene load tracker: each counts once,
// in its own category, under the name of its material. Every worker of the engine's pool is
// held while a task is submitted, so the task stays queued until the test releases them.

#include "EngineLogCapture.h"
#include "HangGuard.h"
#include "HeldAssetImportFixture.h"
#include "HeldJobWorkers.h"
#include "MaterialCompileTestInputs.h"
#include "ModelAssetFbxTestAccess.h"

#include "Assets/ModelAsset.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SceneLoadTrackerTestAccess.h"
#include "StagedTestPaths.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
using GameEngine::Testing::HdrTargetFormats;
using GameEngine::Testing::LaneQueues;
using GameEngine::Testing::StandardDocument;
using GameEngine::Testing::WorkerHold;

namespace
{

// Polls the lanes until a job joins the Awaited lane, for at most kHangGuard.
LaneQueues WaitForAnAwaitedJob(const LaneQueues& before)
{
    LaneQueues now = LaneQueues::Now();
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard(
        [&now, &before]
        {
            now = LaneQueues::Now();
            return now.Awaited != before.Awaited;
        }));
    return now;
}

// Releases `hold` when a held compile task is destroyed unrun (its count of completed tasks moves
// past `completedBefore`), or after kHangGuard. Runs on a thread of its own: every pool worker is held.
void ReleaseAfterTheFirstCancel(const MaterialSystem& materials, WorkerHold& hold, uint64_t completedBefore)
{
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&materials, completedBefore]
                                            { return materials.GetPrewarmProgress().completed != completedBefore; }));
    hold.Release();
}

class CompileLoadReportTest : public Testing::HeldAssetImportFixture
{
  protected:
    void SetUp() override
    {
        HeldAssetImportFixture::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        m_Renderer = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Renderer->Initialize(m_Device.get()));
        SetStagedBuildContext();
    }

    void SetStagedBuildContext()
    {
        // The staged shaders, so a compile reads real GLSL.
        const std::filesystem::path shaders = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(shaders)) << shaders.string();
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaders;
        context.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
        context.IncludeDirs = {shaders};
        Materials().SetMaterialBuildContext(context);
    }

    // A material system that submitted a task drains the engine's pool when it is destroyed,
    // so it goes before the engine shuts down.
    void TearDown() override
    {
        if (m_Renderer)
            m_Renderer->Shutdown();
        m_Renderer.reset();
        HeldAssetImportFixture::TearDown();
    }

    MaterialSystem& Materials() { return m_Renderer->Materials(); }

    void WarmSharedColor(const Material& material)
    {
        Materials().Variants().WarmColorVariant(
            material, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor,
            PrimitiveTopology::TriangleList, MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced,
            FrontFace::CounterClockwise, ColorDepthTest::Material, HdrTargetFormats());
    }

    // Ticks the tracker and returns the row of `id`.
    const SceneLoadTracker::CategoryStatus& Row(const char* id)
    {
        SceneLoadTrackerTestAccess::Tick(m_Tracker,std::chrono::steady_clock::now());
        for (const SceneLoadTracker::CategoryStatus& row : m_Tracker.GetStatus().Categories)
            if (row.Id == id)
                return row;
        ADD_FAILURE() << "the material system reports no " << id << " row";
        static const SceneLoadTracker::CategoryStatus kNone{};
        return kNone;
    }

    // Ticks until the row of `id` has `done` tickets done and none open, for at most kHangGuard.
    ::testing::AssertionResult WaitUntilDone(const char* id, uint64_t done)
    {
        return Tests::HoldsBeforeHangGuard(
            [this, id, done]
            {
                const SceneLoadTracker::CategoryStatus& row = Row(id);
                return row.Done >= done && row.Queued == 0 && row.Running == 0 && row.Background == 0;
            });
    }

    // Waits until the material system's count of returned tasks reaches `completed`, for at most kHangGuard. It does
    // not tick the tracker, so no frame boundary comes between the request and the end of its task.
    ::testing::AssertionResult WaitForCompletedTasks(uint64_t completed) const
    {
        return Tests::HoldsBeforeHangGuard(
            [this, completed] { return m_Renderer->Materials().GetPrewarmProgress().completed >= completed; });
    }

    SceneLoadTracker m_Tracker;
    std::unique_ptr<RenderServices> m_Renderer;
};

} // namespace

TEST_F(CompileLoadReportTest, AModelWarmsAdjacentMatchingMaterialsOnceAndKeepsEveryBase)
{
    const GUID modelGuid = GUID::Generate();
    ModelAsset model(modelGuid, "synthetic://parts.gltf");
    constexpr uint32 kMaterials = 3;
    Vector<Mesh> meshes;
    Vector<ImportedMaterialData> materials;
    for (uint32 index = 0; index < kMaterials; ++index)
    {
        Mesh& mesh = meshes.emplace_back();
        mesh.Name = "Part" + std::to_string(index);
        mesh.Vertices.resize(3);
        mesh.Vertices[1].Position[0] = 1.0f;
        mesh.Vertices[2].Position[1] = 1.0f;
        mesh.Indices = {0u, 1u, 2u};
        mesh.MaterialIndex = index;
        ImportedMaterialData& material = materials.emplace_back();
        material.Name = mesh.Name;
        material.IgnoresVertexColor = index == 2;
    }
    ModelAssetFbxTestAccess::DemoteMasks(model, meshes, materials, {});
    model.SetMeshesForTest(std::move(meshes));

    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const auto before = Materials().GetPrewarmProgress().submitted;
    ASSERT_TRUE(RegisterLoadedModelRenderResources(*m_Renderer, modelGuid, model));
    EXPECT_EQ(Materials().GetPrewarmProgress().submitted - before, kMaterials + 2u);
    hold.Release();
    Materials().FlushAsyncMaterialCompiles();
    for (uint32 index = 0; index < kMaterials; ++index)
    {
        const GUID guid = ModelMaterialBridge::DeriveMaterialGuid(modelGuid, index);
        const Material* material = Materials().Registry().Find(guid);
        ASSERT_NE(material, nullptr);
        EXPECT_TRUE(material->GetMaterialAssetPath().empty());
        EXPECT_TRUE(material->GetGraphicsPipelineId().IsValid());
    }

    const auto after = Materials().GetPrewarmProgress().submitted;
    ASSERT_TRUE(RegisterLoadedModelRenderResources(*m_Renderer, modelGuid, model));
    EXPECT_EQ(Materials().GetPrewarmProgress().submitted - after, 2u);
}

TEST_F(CompileLoadReportTest, ModelWarmSharingRequiresTheSamePathlessInputsAndShaderGeneration)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("ModelWarm"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    MaterialSystem::ModelPrewarmBatch batch;
    const auto submit = [&](MaterialKeyword pass = MaterialKeyword::ForwardPlus)
    {
        const uint64_t before = Materials().GetPrewarmProgress().submitted;
        Materials().PrewarmMaterialVariants(*material, pass, &batch);
        return Materials().GetPrewarmProgress().submitted - before;
    };
    EXPECT_EQ(submit(), 1u);
    EXPECT_EQ(submit(), 0u);
    // A sweep advances the epoch even when the edited file has no dependents.
    Materials().NotifyShaderSourceEdited("unrelated.glsl");
    Materials().DrainPendingShaderSourceEdits();
    EXPECT_EQ(submit(), 1u);
    SetStagedBuildContext();
    EXPECT_EQ(submit(), 1u);
    EXPECT_EQ(submit(MaterialKeyword::None), 1u);
    EXPECT_EQ(submit(), 1u);

    MaterialCompileSpec spec = material->GetCompileSpec();
    spec.surfaceShaderPath = "./" + spec.surfaceShaderPath;
    Material::TestFactory::SetCompileSpec(*material, spec);
    EXPECT_EQ(submit(), 1u);
    Material::TestFactory::SetMaterialAssetPath(*material, TestPaths::StagedRenderingShadersDir() / "local.material");
    EXPECT_EQ(submit(), 1u);
    EXPECT_EQ(submit(), 1u);
    Material::TestFactory::SetMaterialAssetPath(*material, {});
    EXPECT_EQ(submit(), 1u);
    hold.Release();
    Materials().FlushAsyncMaterialCompiles();
}

// A base compile that a draw waits for holds the query, named by its material.
TEST_F(CompileLoadReportTest, AnOnDemandBaseCompileHoldsTheQueryUnderItsMaterialsName)
{
    Materials().ReportLoadingWork(m_Tracker);
    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    Materials().PrewarmMaterialBaseShader(StandardDocument("HeldBaseCompile"), {});

    const SceneLoadTracker::CategoryStatus& queued = Row("shader.base-compile");
    EXPECT_EQ(queued.Queued, 1u);
    EXPECT_EQ(m_Tracker.NameOf(queued.OldestPending), "HeldBaseCompile");
    EXPECT_FALSE(m_Tracker.IsReadyToShow());

    hold.Release();
    EXPECT_TRUE(WaitUntilDone("shader.base-compile", 1)) << m_Tracker.Describe();
    EXPECT_TRUE(m_Tracker.IsReadyToShow()) << m_Tracker.Describe();
}

// The project warm-up compiles for later scenes: it is counted and never holds the query.
TEST_F(CompileLoadReportTest, TheProjectWarmUpIsCountedAndNeverHolds)
{
    Materials().ReportLoadingWork(m_Tracker);
    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    Materials().PrewarmMaterialShaders(StandardDocument("HeldWarmUp"), {}, MaterialKeyword::None);

    const SceneLoadTracker::CategoryStatus& warming = Row("shader.base-compile");
    EXPECT_EQ(warming.Background, 1u);
    EXPECT_FALSE(warming.HoldsReady());
    EXPECT_TRUE(m_Tracker.IsReadyToShow()) << m_Tracker.Describe();

    hold.Release();
    EXPECT_TRUE(WaitUntilDone("shader.base-compile", 1)) << m_Tracker.Describe();
}

// A draw's variant compile counts once, in shader.variant, named by its material: a ticket from
// its submit to the end of the compile, then the gate until the variant is published.
TEST_F(CompileLoadReportTest, ADrawVariantCompileCountsOnceInShaderVariantUnderItsMaterialsName)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("HeldVariant"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    ASSERT_TRUE(material->GetGraphicsPipelineId().IsValid());
    Materials().ReportLoadingWork(m_Tracker);

    PipelineVariantCache& variants = Materials().Variants();
    PipelineFormatKey formats{};
    formats.ColorCount = 1;
    formats.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    formats.DepthFormat = TextureFormat::D32_FLOAT;
    const MaterialKeyword passKeywords =
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows;
    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    variants.WarmColorVariant(*material, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor,
                              PrimitiveTopology::TriangleList, passKeywords, FrontFace::CounterClockwise, ColorDepthTest::Material, formats);
    variants.SubmitPendingVariantCompiles();

    const SceneLoadTracker::CategoryStatus& variant = Row("shader.variant");
    EXPECT_EQ(variant.Queued, 1u);
    EXPECT_EQ(m_Tracker.NameOf(variant.OldestPending), "HeldVariant");
    EXPECT_EQ(variant.WaitingGates, 0u) << "the submitted compile also counts in the gate";
    const SceneLoadTracker::CategoryStatus& base = Row("shader.base-compile");
    EXPECT_EQ(base.Queued + base.Running, 0u) << "the variant compile also counts as a base compile";

    hold.Release();
    EXPECT_TRUE(WaitUntilDone("shader.variant", 1)) << m_Tracker.Describe();
    EXPECT_EQ(Row("shader.variant").WaitingGates, 1u) << "the compiled variant is not published yet";
    variants.ApplyPendingVariantPublishes();
    EXPECT_FALSE(Row("shader.variant").HoldsReady()) << m_Tracker.Describe();
}

// A second material needs its own publication, but an identical, already published color
// variant needs no worker. The load still waits for the publish even without a worker ticket.
TEST_F(CompileLoadReportTest, EqualPublishedColorVariantWaitsForApplyWithoutSubmittingAnotherCompile)
{
    const auto doc = StandardDocument("SharedColor");
    const Material* first = Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    const Material* second = Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    ASSERT_TRUE(first->GetGraphicsPipelineId().IsValid());
    ASSERT_EQ(first->GetGraphicsPipelineId(), second->GetGraphicsPipelineId());
    Materials().ReportLoadingWork(m_Tracker);

    PipelineVariantCache& variants = Materials().Variants();
    WarmSharedColor(*first);
    variants.SubmitPendingVariantCompiles();
    ASSERT_TRUE(WaitUntilDone("shader.variant", 1)) << m_Tracker.Describe();
    variants.ApplyPendingVariantPublishes();

    WarmSharedColor(*second);
    ASSERT_EQ(variants.PendingVariantCompileCount(), 1u);
    const auto submitted = Materials().GetPrewarmProgress().submitted;
    variants.SubmitPendingVariantCompiles();
    EXPECT_EQ(Materials().GetPrewarmProgress().submitted, submitted);
    EXPECT_TRUE(variants.HasPipelineBuildsInFlight(*second));
    ASSERT_TRUE(WaitUntilDone("shader.variant", 1)) << m_Tracker.Describe();
    EXPECT_EQ(Row("shader.variant").Done, 1u);
    EXPECT_EQ(Row("shader.variant").WaitingGates, 1u);
    variants.ApplyPendingVariantPublishes();
    EXPECT_FALSE(Row("shader.variant").HoldsReady()) << m_Tracker.Describe();
    WarmSharedColor(*second);
    EXPECT_EQ(variants.PendingVariantCompileCount(), 0u);
}

// A frame waits for a draw's variant compile, so the compile queues on the Normal lane. The pool
// runs the Background lane last, and the bulk work of a load (a navigation bake) uses it.
TEST_F(CompileLoadReportTest, ADrawVariantCompileQueuesOnTheNormalLane)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("HeldVariantLane"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    Materials().ReportLoadingWork(m_Tracker);

    PipelineFormatKey formats{};
    formats.ColorCount = 1;
    formats.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    formats.DepthFormat = TextureFormat::D32_FLOAT;
    PipelineVariantCache& variants = Materials().Variants();
    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const LaneQueues before = LaneQueues::Now();
    variants.WarmColorVariant(*material, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor,
                              PrimitiveTopology::TriangleList,
                              MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows,
                              FrontFace::CounterClockwise, ColorDepthTest::Material, formats);
    variants.SubmitPendingVariantCompiles();

    ASSERT_EQ(Row("shader.variant").Queued, 1u);
    const LaneQueues after = LaneQueues::Now();
    EXPECT_GE(after.Normal, before.Normal + 1) << "the variant compile is not queued on the Normal lane";
    EXPECT_EQ(after.Background, before.Background) << "the variant compile is queued on the Background lane";

    hold.Release();
    EXPECT_TRUE(WaitUntilDone("shader.variant", 1)) << m_Tracker.Describe();
}

// A frame waits for a device pipeline build, so the build queues on the Normal lane through the
// material system's dispatcher. The pool runs the Background lane last.
TEST_F(CompileLoadReportTest, ADevicePipelineBuildQueuesOnTheNormalLane)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("HeldPipeline"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    ASSERT_TRUE(material->GetGraphicsPipelineId().IsValid());
    Materials().ReportLoadingWork(m_Tracker);

    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const LaneQueues before = LaneQueues::Now();
    ASSERT_EQ(m_Device->RequestGraphicsPipeline(material->GetGraphicsPipelineId(), HdrTargetFormats()),
              Rendering::PipelineBuildState::Pending);

    ASSERT_EQ(Row("gpu.pipeline").Queued, 1u);
    const LaneQueues after = LaneQueues::Now();
    EXPECT_GE(after.Normal, before.Normal + 1) << "the pipeline build is not queued on the Normal lane";
    EXPECT_EQ(after.Background, before.Background) << "the pipeline build is queued on the Background lane";

    hold.Release();
    EXPECT_TRUE(WaitUntilDone("gpu.pipeline", 1)) << m_Tracker.Describe();
}

// A pipeline that a frame may need builds on the Background lane, and the load is ready without it. The first Load
// request holds the load, with the name of the pipeline.
TEST_F(CompileLoadReportTest, ABackgroundPipelineBuildHoldsTheLoadOnlyOnceAFrameAsksForThePipeline)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("MaybeNeeded"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    const Rendering::GraphicsPipelineId pipeline = material->GetGraphicsPipelineId();
    ASSERT_TRUE(pipeline.IsValid());
    Materials().ReportLoadingWork(m_Tracker);

    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const LaneQueues before = LaneQueues::Now();
    ASSERT_EQ(m_Device->RequestGraphicsPipeline(pipeline, HdrTargetFormats(),
                                                Rendering::PipelineBuildPriority::Background),
              Rendering::PipelineBuildState::Pending);
    EXPECT_EQ(Row("gpu.pipeline").Background, 1u);
    EXPECT_TRUE(m_Tracker.IsReadyToShow()) << m_Tracker.Describe();
    EXPECT_GE(LaneQueues::Now().Background, before.Background + 1) << "the build is not queued on the Background lane";

    ASSERT_EQ(m_Device->RequestGraphicsPipeline(pipeline, HdrTargetFormats()), Rendering::PipelineBuildState::Pending);
    EXPECT_EQ(Row("gpu.pipeline").Queued, 1u);
    EXPECT_FALSE(m_Tracker.IsReadyToShow());
    Rendering::GraphicsPipelineDesc desc{};
    ASSERT_TRUE(m_Device->CopyGraphicsPipeline(pipeline, desc));
    ASSERT_FALSE(desc.DebugName.empty());
    EXPECT_NE(m_Tracker.Describe().find(desc.DebugName), std::string::npos) << m_Tracker.Describe();

    hold.Release();
    EXPECT_TRUE(WaitUntilDone("gpu.pipeline", 1)) << m_Tracker.Describe();
}

// A frame that asked for a pipeline still building skipped those draws. The build can land before the next
// frame boundary, and that boundary still holds ready-to-show. One frame that finds the pipeline warm releases it.
TEST_F(CompileLoadReportTest, ALandedBuildHoldsReadyToShowUntilAFrameFindsItsPipelineWarm)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("SkippedDraw"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    const Rendering::GraphicsPipelineId pipeline = material->GetGraphicsPipelineId();
    ASSERT_TRUE(pipeline.IsValid());
    Materials().ReportLoadingWork(m_Tracker);

    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const uint64_t completedBefore = Materials().GetPrewarmProgress().completed;
    ASSERT_EQ(m_Device->RequestGraphicsPipeline(pipeline, HdrTargetFormats()), Rendering::PipelineBuildState::Pending);
    hold.Release();
    ASSERT_TRUE(WaitForCompletedTasks(completedBefore + 1)) << "the pipeline build did not return";

    const SceneLoadTracker::CategoryStatus& landed = Row("gpu.pipeline");
    EXPECT_EQ(landed.Queued + landed.Running, 0u) << "the pipeline build is still open";
    EXPECT_FALSE(m_Tracker.IsReadyToShow()) << "the last frame skipped a draw whose pipeline was building";

    ASSERT_EQ(m_Device->RequestGraphicsPipeline(pipeline, HdrTargetFormats()), Rendering::PipelineBuildState::Warm);
    Row("gpu.pipeline");
    EXPECT_TRUE(m_Tracker.IsReadyToShow()) << m_Tracker.Describe();
}

// A frame that probes for a pipeline still building, after an earlier frame asked for it, also skipped the draw:
// the boundary after the build lands holds ready-to-show too.
TEST_F(CompileLoadReportTest, AWarmProbeOfABuildingPipelineHoldsReadyToShowAfterTheBuildLands)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("ProbedDraw"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    const Rendering::GraphicsPipelineId pipeline = material->GetGraphicsPipelineId();
    ASSERT_TRUE(pipeline.IsValid());
    Materials().ReportLoadingWork(m_Tracker);

    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const uint64_t completedBefore = Materials().GetPrewarmProgress().completed;
    ASSERT_EQ(m_Device->RequestGraphicsPipeline(pipeline, HdrTargetFormats()), Rendering::PipelineBuildState::Pending);
    ASSERT_EQ(Row("gpu.pipeline").Queued, 1u);
    EXPECT_FALSE(m_Device->TryGetWarmGraphicsPipeline(pipeline, HdrTargetFormats()).IsValid());
    hold.Release();
    ASSERT_TRUE(WaitForCompletedTasks(completedBefore + 1)) << "the pipeline build did not return";

    const SceneLoadTracker::CategoryStatus& landed = Row("gpu.pipeline");
    EXPECT_EQ(landed.Queued + landed.Running, 0u) << "the pipeline build is still open";
    EXPECT_FALSE(m_Tracker.IsReadyToShow()) << "the last frame skipped a draw whose pipeline was building";

    EXPECT_TRUE(m_Device->TryGetWarmGraphicsPipeline(pipeline, HdrTargetFormats()).IsValid());
    Row("gpu.pipeline");
    EXPECT_TRUE(m_Tracker.IsReadyToShow()) << m_Tracker.Describe();
}

// A view paused from its first frame holds ready-to-show while the pipelines of its first live frame
// build: the pipeline instance asks for them during the pause, and each build is a gpu.pipeline ticket.
TEST_F(CompileLoadReportTest, APausedViewHoldsReadyToShowWhileItsNodePipelinesBuild)
{
    using namespace GameEngine::Engine::Renderer::Pipeline;
    namespace RG = GameEngine::Rendering::RenderGraph;
    Materials().FlushAsyncMaterialCompiles();
    Materials().ReportLoadingWork(m_Tracker);
    ViewRegistry& views = m_Renderer->Views();
    const ViewId viewId = views.AllocateView("PausedReadyView", views.AllocateCamera("PausedReadyCam"));
    views.SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    ViewClearConfig clear{};
    clear.clearColor = true;
    views.SetViewTargets(viewId, 0, 0, 0, clear);
    views.SetViewWorldPaused(viewId, true);

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    RenderPipelineBlueprint bp;
    bp.pipelineName = "PausedReady";
    bp.resources.push_back(
        {"Source",
         R"({"kind":"texture","scope":"perView","format":"rgba8_unorm","extent":{"scale":[1,1]},"usage":["renderTarget","shaderResource"]})"});
    RenderPipelineBlueprint::Pass pass;
    pass.id = "Final";
    pass.type = "FullscreenShader";
    pass.perView = true;
    pass.passJson =
        R"({"id":"Final","type":"FullscreenShader","inputs":{"uTex":"Source"},"output":"View.Resolve","shaderPkg":"Shaders/copy.shaderpkg"})";
    bp.passes.push_back(pass);
    bp.outputs.push_back({"FinalColor", "View.Resolve"});
    RenderPipelineInstance instance(*m_Renderer, registry);
    instance.SetBlueprint(bp);

    RG::RGResourcePool persistent(m_Device.get());
    RG::RGTransientPool transient(m_Device.get());
    RG::RGUploadRing ring(m_Device.get(), 2, 262144);
    RG::RGFrame frame(m_Device.get(), &persistent, &transient, &ring);
    TextureDesc colorDesc{};
    colorDesc.width = 64;
    colorDesc.height = 64;
    colorDesc.depth = 1;
    colorDesc.mipLevels = 1;
    colorDesc.arrayLayers = 1;
    colorDesc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    colorDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget);
    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    frame.BeginFrame(0);
    const RG::RGTexture color = frame.ImportPersistentTexture("PausedReady.Color", colorDesc);
    m_Renderer->BeginWorldDrawFrame();
    const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, {}, {}}};
    const std::vector<ViewDesc> viewDescs(views.GetViews().begin(), views.GetViews().end());
    instance.Declare(frame, targets, viewDescs);

    EXPECT_EQ(Row("gpu.pipeline").Queued, 1u) << "the paused view asks for the pipeline of its fullscreen node";
    EXPECT_FALSE(m_Tracker.IsReadyToShow()) << m_Tracker.Describe();
    hold.Release();
    EXPECT_TRUE(WaitUntilDone("gpu.pipeline", 1)) << m_Tracker.Describe();
    EXPECT_TRUE(m_Tracker.IsReadyToShow()) << m_Tracker.Describe();
}

// A thread waits for a Blocking device pipeline build, so the material system's dispatcher queues
// the build on the Awaited lane, which every worker takes first.
TEST_F(CompileLoadReportTest, ABlockingDevicePipelineBuildQueuesOnTheAwaitedLane)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("WaitedPipeline"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    const GraphicsPipelineId id = material->GetGraphicsPipelineId();
    ASSERT_TRUE(id.IsValid());

    PipelineFormatKey formats{};
    formats.ColorCount = 1;
    formats.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    formats.DepthFormat = TextureFormat::D32_FLOAT;
    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const LaneQueues before = LaneQueues::Now();
    PipelineHandle built;
    std::thread waiter([this, id, &formats, &built] { built = m_Device->GetOrCreateGraphicsPipeline(id, formats); });
    // No ASSERT until the join: the waiter returns only after the hold is released.
    const LaneQueues queued = WaitForAnAwaitedJob(before);
    hold.Release();
    waiter.join();

    EXPECT_EQ(queued.Awaited, before.Awaited + 1) << "the waited build is not queued on the Awaited lane";
    EXPECT_EQ(queued.Background, before.Background) << "the waited build is queued on the Background lane";
    EXPECT_TRUE(built.IsValid());
}

// Render services released without Shutdown leave no dispatcher on the device: the device builds the
// next pipeline miss on the calling thread and never calls into the released material system.
TEST_F(CompileLoadReportTest, ReleasedRenderServicesLeaveNoPipelineBuildDispatcherOnTheDevice)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("ReleasedPipeline"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    const GraphicsPipelineId pipeline = material->GetGraphicsPipelineId();
    ASSERT_TRUE(pipeline.IsValid());

    m_Renderer.reset();

    EXPECT_EQ(m_Device->RequestGraphicsPipeline(pipeline, HdrTargetFormats()), Rendering::PipelineBuildState::Warm);
}

// A quit during a cold start cancels the queued compiles on purpose: no compile is logged as
// dropped or counted as failed. The base compiles fill the compile gate, so the last of them
// and the draw variant compile wait in the gate until the shutdown cancels them.
TEST_F(CompileLoadReportTest, AQuitCancelsTheQueuedCompilesWithoutFailingThem)
{
    Material* material = Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument("QuitVariant"));
    ASSERT_NE(material, nullptr);
    Materials().FlushAsyncMaterialCompiles();
    ASSERT_TRUE(material->GetGraphicsPipelineId().IsValid());
    Materials().ReportLoadingWork(m_Tracker);

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    Logger::Log::Info("CompileLoadReportTest: the capture is live");

    MaterialSystem& materials = Materials();
    WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const uint64_t completedBefore = materials.GetPrewarmProgress().completed;
    // The gate admits fewer compiles than the pool has workers.
    const std::size_t compiles = EngineCore::GetInstance().GetJobSystem().GetWorkerCount() + 1;
    for (std::size_t index = 0; index < compiles; ++index)
        materials.PrewarmMaterialBaseShader(StandardDocument("QuitBaseCompile"), {});
    PipelineFormatKey formats{};
    formats.ColorCount = 1;
    formats.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    formats.DepthFormat = TextureFormat::D32_FLOAT;
    materials.Variants().WarmColorVariant(
        *material, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor, PrimitiveTopology::TriangleList,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows,
        FrontFace::CounterClockwise, ColorDepthTest::Material, formats);
    materials.Variants().SubmitPendingVariantCompiles();
    EXPECT_EQ(Row("shader.base-compile").Queued, compiles);
    EXPECT_EQ(Row("shader.variant").Queued, 1u);

    // The shutdown cancels the queued compiles and then waits for the admitted ones, which run
    // only on released workers: release them when the first canceled compile is destroyed.
    std::thread releaser(ReleaseAfterTheFirstCancel, std::cref(materials), std::ref(hold), completedBefore);
    m_Renderer->Shutdown();
    releaser.join();
    Logger::Log::Flush();

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the capture is live"), 1u);
    const std::string canceled = TestLog::FirstLineContaining(lines, "shutdown canceled ");
    ASSERT_FALSE(canceled.empty());
    EXPECT_GE(std::stoul(canceled.substr(canceled.find("canceled ") + 9)), 2u) << canceled;
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "dropped before it completed"), 0u)
        << TestLog::FirstLineContaining(lines, "dropped before it completed");
    SceneLoadTrackerTestAccess::Tick(m_Tracker,std::chrono::steady_clock::now());
    for (const SceneLoadTracker::CategoryStatus& row : m_Tracker.GetStatus().Categories)
        EXPECT_EQ(row.Failed, 0u) << row.Id;
    m_Renderer.reset();
}
