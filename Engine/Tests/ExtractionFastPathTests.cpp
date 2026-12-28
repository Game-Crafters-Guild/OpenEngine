// Locks of the dirty-feed extraction. The fast path patches a real GPUScene, so each test needs a device
// (GTEST_SKIP without Vulkan). A harness without the feed takes the full lane in each frame, as a thumbnail
// world does: it is the reference lane.
//
// Frame model: tests emulate the engine tick — ProcessCommands, hierarchy,
// extraction, then exactly one feed Swap per frame (extraction runs at most
// once per swap window in the real tick structure).

#include <gtest/gtest.h>

#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Camera.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "ECSModules/Rendering/Systems/MorphTargetSystem.h"
#include "ECSModules/Rendering/Systems/RecentlyChangedCasters.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "ECSModules/Rendering/Systems/SkinningUploadSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"

#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/Components.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"

#include "Components/Hierarchy.h"
#include "Components/SceneViewHidden.h"
#include "Components/Transform.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/GIEmitter.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/LODGroup.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Components/Rendering/PostProcessEffects/ScreenSpaceReflectionsEffect.h"
#include "Components/Rendering/PostProcessEffects/VignetteEffect.h"
#include "Components/Rendering/PostProcessEffects/VolumetricFogEffect.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"

#include "Engine/Rendering/Systems/InstanceRowOverrides.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/CascadeShadowCache.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Engine/Rendering/ShadowCasterChangeStage.h"
#include "Assets/AssetManager.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "FileSystem/FileReadQueue.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/ParticleProcessor/ParticleProcessorRegistry.h"
#include "Particles/Processors/ParticleDragProcessor.h"
#include "Particles/Rendering/ParticleMaterials.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/WorldPosition.h"

#include "Assets/ModelAsset.h" // Mesh/Vertex for registry fixtures
#include "AssetCore/GUID.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/FrustumCullingStrategy.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "FramePools.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/SettleThreadScratch.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::ECS;
using namespace GameEngine::Components;

#include "ExtractionHarness.h"

using namespace GameEngine::Testing::ExtractionFastPath;

namespace
{

// Mask the worldKey (upper 16 bits of GPUInstance.flags) so instance bytes
// captured against two different Worlds compare equal — the key is a hash of
// the (necessarily distinct) worldIds and is the single legitimate cross-run
// difference in a scripted A/B scenario.
std::vector<GPUInstance> MaskedInstances(const std::vector<GPUInstance>& in)
{
    std::vector<GPUInstance> out = in;
    for (auto& inst : out)
        inst.flags &= 0x0000FFFFu;
    return out;
}

struct SubmissionSnapshot
{
    uint32 viewId = 0;
    uint64 meshHandle = 0;
    GUID materialGuid{};
    uint32 instanceIndex = 0;
    uint32 renderLayerMask = 0;
    uint32 flagsMasked = 0;

    bool operator==(const SubmissionSnapshot&) const = default;
};

std::vector<SubmissionSnapshot> SnapshotSubmissions(
    std::span<const WorldSubmissionRecord> subs)
{
    std::vector<SubmissionSnapshot> out;
    out.reserve(subs.size());
    for (const auto& s : subs)
    {
        SubmissionSnapshot snap;
        snap.viewId = static_cast<uint32>(s.viewId);
        snap.meshHandle = static_cast<uint64>(s.meshHandle);
        snap.materialGuid = s.material ? s.material->GetGuid() : GUID::Null();
        snap.instanceIndex = s.instanceIndex;
        snap.renderLayerMask = s.renderLayerMask.Bits;
        snap.flagsMasked = s.flags & 0x0000FFFFu;
        out.push_back(snap);
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// T4 — lane parity (the headline lock): a scripted mover scene stepped N
// frames produces byte-identical GPUScene instances (worldKey masked — the
// hash of the necessarily-distinct worldIds is the one legitimate cross-run
// difference), identical submissions and identical digests, with the feed and
// without it.
// ---------------------------------------------------------------------------
namespace
{
struct ParityCapture
{
    std::vector<std::vector<GPUInstance>> instancesPerFrame;
    std::vector<std::vector<SubmissionSnapshot>> submissionsPerFrame;
    std::vector<uint64> digestPerFrame;
    uint32 fastFrames = 0;
};

ParityCapture RunParityScenario(Rendering::IDevice* device, bool fastPath)
{
    ParityCapture cap;
    ExtractionHarness h;
    if (!h.Initialize(device, fastPath))
        return cap;

    constexpr int kRenderables = 12;
    constexpr int kMovers = 4;
    constexpr int kFrames = 8;
    std::vector<ECS::Entity> entities;
    for (int i = 0; i < kRenderables; ++i)
        entities.push_back(h.SpawnRenderable(static_cast<float>(i), 0.0f, 0.0f));

    for (int frame = 0; frame < kFrames; ++frame)
    {
        if (frame >= 2)
        {
            // Deterministic mover pattern once both lanes had a chance to
            // settle (frames 0-1 are structurally noisy on both lanes).
            for (int m = 0; m < kMovers; ++m)
                entities[static_cast<size_t>(m)].Set(
                    MakeTransformAt(static_cast<float>(m), 1.0f + static_cast<float>(frame), 0.0f));
        }
        h.StepFrame();
        cap.instancesPerFrame.push_back(MaskedInstances(h.rs.GetGPUScene()->GetInstances()));
        cap.submissionsPerFrame.push_back(
            SnapshotSubmissions(h.extraction->GetSubmissionsForTest()));
        cap.digestPerFrame.push_back(h.rs.GetWorldRenderContentDigest(h.worldId));
        if (h.Stats().FastFrame != 0)
            ++cap.fastFrames;
    }
    return cap;
}
} // namespace

TEST_F(ExtractionFastPathTest, LaneParityInstancesSubmissionsDigest)
{
    ParityCapture off = RunParityScenario(m_Device, false);
    ParityCapture on = RunParityScenario(m_Device, true);

    ASSERT_EQ(off.instancesPerFrame.size(), on.instancesPerFrame.size());
    ASSERT_FALSE(off.instancesPerFrame.empty());
    EXPECT_EQ(off.fastFrames, 0u) << "OFF lane must never take the fast path";
    EXPECT_GT(on.fastFrames, 0u) << "ON lane never engaged — the parity test is vacuous";

    for (size_t f = 0; f < off.instancesPerFrame.size(); ++f)
    {
        const auto& a = off.instancesPerFrame[f];
        const auto& b = on.instancesPerFrame[f];
        ASSERT_EQ(a.size(), b.size()) << "frame " << f;
        ASSERT_FALSE(a.empty()) << "frame " << f;
        EXPECT_EQ(0, std::memcmp(a.data(), b.data(), a.size() * sizeof(GPUInstance)))
            << "GPUScene instance bytes diverged at frame " << f;
        EXPECT_EQ(off.submissionsPerFrame[f], on.submissionsPerFrame[f])
            << "submissions diverged at frame " << f;
        EXPECT_EQ(off.digestPerFrame[f], on.digestPerFrame[f])
            << "content digest diverged at frame " << f;
    }
}

namespace
{
// The GPU scene's refusal lines that name a row limit of 4, after the asynchronous dispatch drains.
std::size_t CountRowLimitLines(const std::vector<std::string>& lines)
{
    Logger::Log::Flush();
    return static_cast<std::size_t>(std::count_if(lines.begin(), lines.end(), [](const std::string& line)
                                                  { return line.find("limit of 4 instance rows") != std::string::npos; }));
}
} // namespace

// A world with more renderers than the GPU scene's row limit: the renderers past the limit get no
// row and no submission, so none of them is drawn in part. The stats count them, and the GPU scene logs
// one error per episode. A renderer that stops drawing frees a row, and the same pass draws a refused renderer in
// it: no slot is free at the next buffer update, so the episode goes on and logs nothing more.
TEST_F(ExtractionFastPathTest, RenderersPastTheRowLimitAreRefusedReportedAndLetInWhenARowFrees)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);

    constexpr uint32 kLimit = 4u;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true, nullptr, kLimit));
    std::vector<ECS::EntityHandle> spawned;
    for (uint32 i = 0; i < kLimit + 2u; ++i)
        spawned.push_back(h.SpawnRenderable(static_cast<float>(i), 0.0f, 0.0f).GetHandle());
    h.StepFrame();

    const GPUScene& scene = *h.rs.GetGPUScene();
    EXPECT_EQ(scene.GetInstanceCount(), kLimit) << "a renderer past the limit got a GPU scene row";
    EXPECT_EQ(h.Stats().SubmissionCount, kLimit) << "a renderer past the limit was submitted for drawing";
    EXPECT_EQ(h.Stats().RefusedRowCount, 2u);
    uint32 slotless = 0u;
    h.world->Query<ECS::Read<MeshGPUData>>().Each(
        [&slotless](const MeshGPUData& data) { slotless += data.instanceIndex == GPUScene::kInvalidInstanceIndex ? 1u : 0u; });
    EXPECT_EQ(slotless, 2u);

    ASSERT_TRUE(h.PrimeToFastPath());
    h.SpawnRenderable(9.0f, 0.0f, 0.0f);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_EQ(h.Stats().RefusedRowCount, 3u) << "a pass did not count every refused renderer";
    EXPECT_EQ(h.Stats().SubmissionCount, kLimit);
    EXPECT_EQ(CountRowLimitLines(lines), 1u) << "a refusal that goes on must not log again";

    // The extraction releases the row of a renderer that loses its MeshRenderer (ReleaseUngatheredInstances). A
    // destroyed entity's row is released by the engine world's remove hook, which this harness world lacks.
    const ECS::EntityHandle drawn = spawned.front();
    ASSERT_NE(h.world->GetComponent<MeshGPUData>(drawn)->instanceIndex, GPUScene::kInvalidInstanceIndex);
    h.world->RemoveComponent<MeshRenderer>(drawn);
    h.StepFrame();
    EXPECT_EQ(h.Stats().SubmissionCount, kLimit) << "the freed row was not given to a refused renderer";
    EXPECT_EQ(h.Stats().RefusedRowCount, 2u);
    EXPECT_EQ(scene.GetLiveInstanceCount(), kLimit);
    EXPECT_EQ(CountRowLimitLines(lines), 1u) << "a row freed and filled in one pass must not start a new episode";
}

// A second world on the same render services (a thumbnail or an asset preview) extracts after the scene. The
// scene's extraction statistics still describe the scene.
TEST_F(ExtractionFastPathTest, AnotherWorldsExtractionLeavesTheScenesStatisticsAlone)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    for (uint32 i = 0; i < 3u; ++i)
        h.SpawnRenderable(static_cast<float>(i), 0.0f, 0.0f);
    h.StepFrame();
    ASSERT_EQ(h.Stats().RecordCount, 3u);

    World preview;
    const ViewId previewView = h.rs.Views().AllocateView("PreviewView", h.cameraId);
    h.rs.Views().SetViewWorldId(previewView, preview.GetWorldId());
    h.rs.Views().SetViewRenderLayerMask(previewView, GameEngine::Rendering::RenderLayerMask::Default());
    ECS::Entity previewEntity = preview.Create();
    previewEntity.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer renderer{};
    renderer.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    renderer.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    renderer.materialAssetGuid.Set(h.materialGuid);
    previewEntity.Set(renderer);
    preview.ProcessCommands();
    TransformHierarchySystem previewHierarchy;
    RenderExtractionSystem previewExtraction(&h.rs);
    previewHierarchy.Update(preview, kDt);
    previewExtraction.Update(preview, kDt);

    EXPECT_EQ(previewExtraction.GetStats().RecordCount, 1u);
    EXPECT_EQ(h.Stats().RecordCount, 3u) << "the scene's record count reports the preview world";
    h.rs.Views().ReleaseView(previewView);
}

// ---------------------------------------------------------------------------
// T5 — escalation matrix: each enumerated trigger provably escalates, and the
// post-escalation state matches what an always-full run would produce.
// ---------------------------------------------------------------------------

// Spawning escalates; so does a world reset: Clear() + respawn recovers through
// E4, and the feed's swap generation is monotonic across the reset so the cadence
// guard cannot be faked.
TEST_F(ExtractionFastPathTest, SpawnEscalatesViaStructuralVersion)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    const uint32 before = h.rs.GetGPUScene()->GetInstanceCount();
    ECS::Entity spawned = h.SpawnRenderable(5.0f, 0.0f, 0.0f);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationStructuralChange,
              0u);
    EXPECT_GT(h.rs.GetGPUScene()->GetInstanceCount(), before)
        << "the escalated full pass must create the new instance";
    auto* mg = h.world->GetComponent<MeshGPUData>(spawned.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_NE(mg->instanceIndex, 0xFFFFFFFFu);

    // One full frame consumed the trigger; fast path resumes.
    ASSERT_TRUE(h.PrimeToFastPath());

    const uint64 genBefore = h.world->GetComponentDirtyFeed().SwapGeneration();
    h.world->Clear();
    EXPECT_GE(h.world->GetComponentDirtyFeed().SwapGeneration(), genBefore)
        << "swap generation must be monotonic across World::Clear";

    ECS::Entity respawned = h.SpawnRenderable(2.0f, 0.0f, 0.0f);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationStructuralChange,
              0u);
    mg = h.world->GetComponent<MeshGPUData>(respawned.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_NE(mg->instanceIndex, 0xFFFFFFFFu);
    ASSERT_TRUE(h.PrimeToFastPath());
}

// Transform requires WorldTransform and MeshRenderer requires MeshGPUData: a
// spawned renderable holds both from its creation, so the tick that first
// draws it moves no archetype (no lazy add from the hierarchy or extraction).
TEST_F(ExtractionFastPathTest, SpawnHoldsItsDerivedComponentsBeforeTheFirstTick)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    constexpr size_t kSpawned = 256;
    const std::vector<EntityHandle> batch =
        h.world->CreateBatchHandle(kSpawned, MakeTransformAt(1.0f, 2.0f, 3.0f), mr);
    const ECS::Entity single = h.SpawnRenderable(4.0f, 0.0f, 0.0f);

    for (const EntityHandle entity : batch)
    {
        ASSERT_NE(h.world->GetComponent<WorldTransform>(entity), nullptr);
        const auto* mg = h.world->GetComponent<MeshGPUData>(entity);
        ASSERT_NE(mg, nullptr);
        EXPECT_EQ(mg->instanceIndex, 0xFFFFFFFFu) << "a new MeshGPUData starts unassigned";
    }
    ASSERT_NE(h.world->GetComponent<WorldTransform>(single.GetHandle()), nullptr);
    ASSERT_NE(h.world->GetComponent<MeshGPUData>(single.GetHandle()), nullptr);

    const std::size_t structuralBefore = h.world->GetStructuralChangeVersion();
    h.StepFrame();
    EXPECT_EQ(h.world->GetStructuralChangeVersion(), structuralBefore)
        << "the tick after the spawn moved archetypes";
    for (const EntityHandle entity : batch)
        EXPECT_NE(h.world->GetComponent<MeshGPUData>(entity)->instanceIndex, 0xFFFFFFFFu);
    EXPECT_NE(h.world->GetComponent<MeshGPUData>(single.GetHandle())->instanceIndex, 0xFFFFFFFFu);
}

// S8b counter: k renderables spawned into a primed world of N re-prepare the
// chunks they landed in, not all N.
TEST_F(ExtractionFastPathTest, SpawnIntoAPrimedWorldPreparesOnlyTheChangedChunks)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    constexpr uint32 kPrimed = 2000;
    constexpr uint32 kSpawned = 4;
    h.world->CreateBatchHandle(kPrimed, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
    ASSERT_TRUE(h.PrimeToFastPath());

    const std::vector<EntityHandle> spawned =
        h.world->CreateBatchHandle(kSpawned, MakeTransformAt(1.0f, 0.0f, 0.0f), HarnessRenderer(h));
    h.StepFrame();

    const uint32 prepared = h.Stats().RebuildCount + h.Stats().SkippedCount;
    EXPECT_GE(prepared, kSpawned);
    EXPECT_LT(prepared, kPrimed / 2) << "a spawn of " << kSpawned << " re-prepared " << prepared
                                    << " of " << kPrimed + kSpawned << " renderables";
    for (const EntityHandle entity : spawned)
        EXPECT_NE(h.world->GetComponent<MeshGPUData>(entity)->instanceIndex, 0xFFFFFFFFu);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), static_cast<size_t>(kPrimed + kSpawned));
}

// A destroyed renderable's freed slot drops exactly its submissions on the
// delta lane; a disable (no slot freed) sends the frame to the full lane,
// which tombstones it.
TEST_F(ExtractionFastPathTest, DeltaLaneDropsReleasedSlotsAndDefersDisablesToTheFullLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    const std::vector<EntityHandle> entities =
        h.world->CreateBatchHandle(64, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
    ASSERT_TRUE(h.PrimeToFastPath());

    h.world->DestroyEntityImmediate(entities[3]);
    h.world->DestroyEntityImmediate(entities[40]);
    h.StepFrame();
    EXPECT_EQ(h.Stats().DeltaFrame, 1u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 62u);

    ECS::Entity(h.world.get(), entities[10]).SetEnabled(false);
    h.world->ProcessCommands();
    h.StepFrame();
    EXPECT_EQ(h.Stats().DeltaFrame, 0u) << "a disable has no freed slot to account for it";
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 61u);
    g_ReleaseScene = nullptr;
}

namespace
{
// A carrier is destroyed and a renderable is created on its entity index in one
// frame. Then the new renderable moves on a fast frame, and its row must follow.
void CheckRenderableOnADestroyedCarriersIndex(Rendering::IDevice* device, bool newRenderableCarries)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(device, true));
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    for (int i = 0; i < 4; ++i)
        h.SpawnRenderable(static_cast<float>(i), 2.0f, 0.0f);
    ECS::Entity carrier = h.SpawnRenderable(0.0f, 3.0f, 0.0f);
    carrier.Set(AnimatorRef{});
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());

    const EntityHandle old = carrier.GetHandle();
    h.world->DestroyEntityImmediate(old);
    ECS::Entity reused = h.SpawnRenderable(1.0f, 0.0f, 0.0f);
    if (newRenderableCarries)
        reused.Set(AnimatorRef{});
    ASSERT_EQ(reused.GetHandle().Index, old.Index) << "the new renderable did not take the destroyed carrier's index";
    ASSERT_NE(reused.GetHandle(), old);
    h.StepFrame();
    ASSERT_EQ(h.Stats().DeltaFrame, 1u) << "the frame did not take the delta lane";

    *h.world->GetComponentForWrite<Transform>(reused.GetHandle()) = MakeTransformAt(7.0f, 0.0f, 0.0f);
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u) << "the move did not take the fast lane";
    const MeshGPUData* meshGpu = h.world->GetComponent<MeshGPUData>(reused.GetHandle());
    ASSERT_NE(meshGpu, nullptr);
    ASSERT_LT(meshGpu->instanceIndex, h.rs.GetGPUScene()->GetInstances().size());
    EXPECT_FLOAT_EQ(h.rs.GetGPUScene()->GetInstances()[meshGpu->instanceIndex].transform.Data()[12], 7.0f)
        << "the row of the renderable on the destroyed carrier's index did not follow its move";
    g_ReleaseScene = nullptr;
}
} // namespace

// Between two full passes, the always-refresh subset tells an entity on a reused
// index from the destroyed carrier by the version in its id.
TEST_F(ExtractionFastPathTest, AnEntityOnADestroyedCarriersIndexIsNotTakenForTheCarrier)
{
    {
        SCOPED_TRACE("the new renderable is not a carrier");
        CheckRenderableOnADestroyedCarriersIndex(m_Device, false);
    }
    {
        SCOPED_TRACE("the new renderable is a carrier");
        CheckRenderableOnADestroyedCarriersIndex(m_Device, true);
    }
}

// A carrier of the always-refresh subset that moves in a frame the delta lane
// re-prepares its chunk keeps its motion vector: the subset refresh that runs
// after the delta lane must not read the latch the delta rebuild just set as a
// stopped mover's settle.
TEST_F(ExtractionFastPathTest, DeltaLaneKeepsAMovingCarriersMotionVector)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity carrier = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    carrier.Set(AnimatorRef{});
    LocalBounds bounds{};
    bounds.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    carrier.Set(bounds);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());

    // Moved and its LocalBounds edited in one frame: the probe sends the frame
    // to the delta lane, which re-prepares the carrier's chunk.
    *h.world->GetComponentForWrite<Transform>(carrier.GetHandle()) = MakeTransformAt(5.0f, 0.0f, 0.0f);
    h.world->GetComponentForWrite<LocalBounds>(carrier.GetHandle())->Box.halfExtents = {2.0f, 2.0f, 2.0f};
    h.StepFrame();
    ASSERT_EQ(h.Stats().DeltaFrame, 1u) << "the frame did not take the delta lane";

    const MeshGPUData* meshGpu = h.world->GetComponent<MeshGPUData>(carrier.GetHandle());
    ASSERT_NE(meshGpu, nullptr);
    const GPUInstance& row = h.rs.GetGPUScene()->GetInstances()[meshGpu->instanceIndex];
    EXPECT_FLOAT_EQ(row.transform.Data()[12], 5.0f);
    EXPECT_FLOAT_EQ(row.prevTransform.Data()[12], 0.0f) << "the delta frame zeroed the moving carrier's motion vector";
}

// A renderable created after the hierarchy ran this tick (an OnPostSimulation
// spawn) has an unresolved WorldTransform (Version 0). Extraction does not draw
// it at the origin: it gets no slot this frame, and on the next frame it
// appears at its placed pose with no motion from anywhere else.
TEST_F(ExtractionFastPathTest, RenderableSpawnedAfterTheHierarchyWaitsForItsPose)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    h.world->ProcessCommands();
    h.hierarchy.Update(*h.world, kDt);
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    const EntityHandle late = h.world->CreateHandle(MakeTransformAt(50.0f, 0.0f, 0.0f), mr);
    h.extraction->Update(*h.world, kDt);
    h.world->SwapComponentDirtyFeed();
    EXPECT_EQ(h.world->GetComponent<MeshGPUData>(late)->instanceIndex, 0xFFFFFFFFu)
        << "an unresolved pose was given a slot (drawn at the origin)";

    h.StepFrame();
    const uint32 slot = h.world->GetComponent<MeshGPUData>(late)->instanceIndex;
    ASSERT_NE(slot, 0xFFFFFFFFu) << "the renderable never appeared once its pose resolved";
    const GPUInstance& row = h.rs.GetGPUScene()->GetInstances()[slot];
    EXPECT_FLOAT_EQ(row.transform.Data()[12], 50.0f);
    EXPECT_EQ(std::memcmp(row.prevTransform.Data(), row.transform.Data(), sizeof(float) * 16), 0)
        << "the first drawn frame carries motion from a pose it never had";
}

namespace
{
MeshRenderer RendererWithMaterial(const ExtractionHarness& h, const GUID& guid)
{
    MeshRenderer mr = HarnessRenderer(h);
    mr.materialAssetGuid.Set(guid);
    return mr;
}

// The handle of an unregistered mesh names no mesh again: the registry gives a new handle to each registration.
MeshRenderer RendererOfAMeshThatLeft(ExtractionHarness& h)
{
    MeshGPURegistry& meshes = h.rs.GetMeshGPURegistry();
    const MeshGPUKey key{FixedGuid(0x7D), 0};
    MeshRenderer mr = HarnessRenderer(h);
    mr.meshGpuHandleId = static_cast<uint64>(meshes.RegisterSubmesh(key, TriangleMesh(1.0f)));
    EXPECT_TRUE(meshes.UnregisterSubmesh(key));
    return mr;
}

// What one lane left for every live entity, independent of slot numbering:
// each renderable's instance row (flags masked as the lane-parity locks do)
// with the mesh upload it was prepared from, and its submissions, keyed by entity.
struct LaneState
{
    FlatMap<EntityHandle, std::vector<uint8>> rows;
    std::vector<std::tuple<EntityHandle, uint32, uint32, uint32, uint64, GUID>> submissions;
    uint64 digest = 0;
    bool operator==(const LaneState& other) const
    {
        return std::ranges::equal(rows, other.rows) && submissions == other.submissions && digest == other.digest;
    }
};

LaneState CaptureLane(ExtractionHarness& h)
{
    LaneState state;
    FlatMap<uint32, EntityHandle> entityOfSlot;
    const auto& instances = h.rs.GetGPUScene()->GetInstances();
    h.world->Query<ECS::Read<MeshGPUData>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle e, const MeshGPUData& mg)
        {
            if (mg.instanceIndex == 0xFFFFFFFFu || mg.instanceIndex >= instances.size())
                return;
            entityOfSlot.InsertOrAssign(mg.instanceIndex, e);
            GPUInstance row = instances[mg.instanceIndex];
            row.flags &= 0x0000FFFFu;
            row.runtimeId = row.runtimeId != 0u ? 1u : 0u; // each run plays a runtime of its own
            std::vector<uint8> bytes(sizeof(GPUInstance) + sizeof(mg.LastMeshUploadSequence));
            std::memcpy(bytes.data(), &row, sizeof(GPUInstance));
            std::memcpy(bytes.data() + sizeof(GPUInstance), &mg.LastMeshUploadSequence,
                        sizeof(mg.LastMeshUploadSequence));
            state.rows.InsertOrAssign(e, std::move(bytes));
        });
    for (const auto& sub : h.extraction->GetSubmissionsForTest())
    {
        const EntityHandle* const owner = entityOfSlot.Find(sub.instanceIndex);
        state.submissions.emplace_back(owner ? *owner : EntityHandle{},
                                       static_cast<uint32>(sub.viewId), sub.renderLayerMask.Bits,
                                       sub.flags & 0x0000FFFFu, static_cast<uint64>(sub.meshHandle),
                                       sub.material ? sub.material->GetGuid() : GUID{});
    }
    std::sort(state.submissions.begin(), state.submissions.end());
    state.digest = h.rs.GetWorldRenderContentDigest(h.worldId);
    return state;
}

struct ParityRun
{
    std::vector<LaneState> frames;
    uint32 deltaFrames = 0;
};

EntityHandle PickLive(const std::vector<EntityHandle>& live, std::mt19937& rng)
{
    return live[std::uniform_int_distribution<size_t>(0, live.size() - 1)(rng)];
}

// What a parity sequence does beside its structural edits.
enum class ParityExtra
{
    None,
    LateMaterial, // every second batch before frame 25 draws a material whose pipeline arrives at frame 25
    Waiting,      // every second batch has no mesh; in each frame, renderers get a mesh and lose a mesh or a material
    MeshChanges,  // every second batch draws a mesh that is replaced, emptied, unregistered and registered again
    Animated      // batches play a skeleton, hold morph weights or are rigid, and the skeleton's palette row moves
};

// One random change of the mesh of `key`: new vertices, no content, or gone. Returns its handle.
MeshGPUHandle ChangeMesh(MeshGPURegistry& meshes, const MeshGPUKey& key, int frame, std::mt19937& rng)
{
    const int change = std::uniform_int_distribution<int>(0, 7)(rng);
    if (change < 3)
        meshes.RegisterSubmesh(key, TriangleMesh(1.0f + static_cast<float>(frame)));
    else if (change == 3)
        meshes.RegisterSubmesh(key, Mesh{});
    else if (change == 4)
        meshes.UnregisterSubmesh(key);
    return meshes.FindHandle(key);
}

// Gives a renderer of an Animated sequence what its frame's batch plays: a skeleton, morph weights or nothing.
void AnimateParityRenderer(ExtractionHarness& h, EntityHandle e, int frame, const PosedRuntime& posed)
{
    ECS::Entity part(h.world.get(), e);
    if (frame % 3 == 0)
        PlaySkeleton(part, posed.SkeletonId, posed.RuntimeId);
    else if (frame % 3 == 1)
        part.Set(MorphTargetWeights{});
}

// One seeded sequence of spawns, destroys, layer edits, moves and disable
// toggles, applied identically on either lane.
ParityRun RunStructuralParity(Rendering::IDevice* device, bool fastPath, uint32 seed,
                              ParityExtra extra = ParityExtra::None)
{
    constexpr int kArrivalFrame = 25;
    ParityRun run;
    ExtractionHarness h;
    if (!h.Initialize(device, fastPath))
        return run;
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    Material* compiling =
        extra == ParityExtra::LateMaterial ? RegisterMaterialWithoutPipeline(h, FixedGuid(0x7B)) : nullptr;
    const MeshGPUKey changingKey{FixedGuid(0x3A), 0};
    const PosedRuntime posed = extra == ParityExtra::Animated ? MakePosedRuntime(64u) : PosedRuntime{};
    std::mt19937 rng(seed);
    std::vector<EntityHandle> live =
        h.world->CreateBatchHandle(200, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
    for (int frame = 0; frame < 40; ++frame)
    {
        if (compiling && frame == kArrivalFrame)
            Material::TestFactory::SetGraphicsPipelineId(*compiling, Rendering::GraphicsPipelineId{1u});
        const bool compilingBatch = compiling && frame < kArrivalFrame && frame % 2 == 0;
        MeshRenderer renderer = compilingBatch ? RendererWithMaterial(h, FixedGuid(0x7B)) : HarnessRenderer(h);
        if (extra == ParityExtra::MeshChanges)
        {
            const MeshGPUHandle changing = ChangeMesh(h.rs.GetMeshGPURegistry(), changingKey, frame, rng);
            if (changing.IsValid() && frame % 2 == 0)
                renderer.meshGpuHandleId = static_cast<uint64>(changing);
        }
        if (extra == ParityExtra::Waiting && frame % 2 == 0)
            renderer.meshGpuHandleId = 0u;
        const int spawns = std::uniform_int_distribution<int>(0, 24)(rng);
        for (const EntityHandle e : h.world->CreateBatchHandle(
                 static_cast<size_t>(spawns), MakeTransformAt(static_cast<float>(frame), 0.0f, 0.0f), renderer))
        {
            if (extra == ParityExtra::Animated)
                AnimateParityRenderer(h, e, frame, posed);
            live.push_back(e);
        }
        if (extra == ParityExtra::Animated && frame % 5 == 0)
            SkeletonStore::Instance().GetRuntime(posed.RuntimeId)->SetAtlasPaletteOffset(64u * (1u + frame % 3));
        for (int i = std::uniform_int_distribution<int>(0, 8)(rng); i > 0 && live.size() > 1; --i)
        {
            const size_t index = std::uniform_int_distribution<size_t>(0, live.size() - 1)(rng);
            h.world->DestroyEntityImmediate(live[index]);
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(index));
        }
        if (extra == ParityExtra::Waiting)
        {
            for (int i = 0; i < 4; ++i)
                *h.world->GetComponentForWrite<MeshRenderer>(PickLive(live, rng)) = HarnessRenderer(h);
            h.world->GetComponentForWrite<MeshRenderer>(PickLive(live, rng))->meshGpuHandleId = 0u;
            h.world->GetComponentForWrite<MeshRenderer>(PickLive(live, rng))->materialAssetGuid.Set(GUID::Null());
        }
        if (std::uniform_int_distribution<int>(0, 3)(rng) == 0)
            h.world->GetComponentForWrite<MeshRenderer>(PickLive(live, rng))->RenderLayers.Bits ^= 0x2u;
        for (int i = 0; i < 6; ++i)
            *h.world->GetComponentForWrite<Transform>(PickLive(live, rng)) =
                MakeTransformAt(static_cast<float>(i), static_cast<float>(frame), 1.0f);
        if (std::uniform_int_distribution<int>(0, 5)(rng) == 0)
        {
            ECS::Entity toggled(h.world.get(), PickLive(live, rng));
            toggled.SetEnabled(!toggled.IsEnabled());
        }
        h.world->ProcessCommands();
        h.StepFrame();
        run.deltaFrames += h.Stats().DeltaFrame;
        run.frames.push_back(CaptureLane(h));
    }
    g_ReleaseScene = nullptr;
    return run;
}
} // namespace

// P1 parity guard: the delta lane leaves every renderable's instance row, its
// submissions and the membership digest exactly where the full lane does.
TEST_F(ExtractionFastPathTest, StructuralDeltaMatchesTheFullLaneOnRandomSequences)
{
    for (const uint32 seed : {11u, 29u, 47u})
    {
        const ParityRun delta = RunStructuralParity(m_Device, true, seed);
        const ParityRun full = RunStructuralParity(m_Device, false, seed);
        ASSERT_EQ(delta.frames.size(), full.frames.size());
        EXPECT_GT(delta.deltaFrames, 10u) << "the sequence never exercised the delta lane";
        for (size_t frame = 0; frame < delta.frames.size(); ++frame)
        {
            const LaneState& d = delta.frames[frame];
            const LaneState& f = full.frames[frame];
            ASSERT_TRUE(d == f) << "seed " << seed << " frame " << frame << ": rows " << d.rows.Size() << " vs "
                                << f.rows.Size() << " (equal " << std::ranges::equal(d.rows, f.rows) << "), submissions "
                                << d.submissions.size() << " vs " << f.submissions.size() << " (equal "
                                << (d.submissions == f.submissions) << "), digest equal " << (d.digest == f.digest);
        }
    }
}

// The same guard while a material loads: records left pending are retried on the delta lane, also when they are
// destroyed, disabled or edited before the material arrives, and the lanes still agree on rows, submissions and digest.
TEST_F(ExtractionFastPathTest, StructuralDeltaMatchesTheFullLaneWhileAMaterialLoads)
{
    for (const uint32 seed : {11u, 29u, 47u})
    {
        const ParityRun delta = RunStructuralParity(m_Device, true, seed, ParityExtra::LateMaterial);
        const ParityRun full = RunStructuralParity(m_Device, false, seed, ParityExtra::LateMaterial);
        ASSERT_EQ(delta.frames.size(), full.frames.size());
        EXPECT_GT(delta.deltaFrames, 20u) << "pending records kept the frames on the full lane";
        for (size_t frame = 0; frame < delta.frames.size(); ++frame)
        {
            const LaneState& d = delta.frames[frame];
            const LaneState& f = full.frames[frame];
            ASSERT_TRUE(d == f) << "seed " << seed << " frame " << frame << ": rows " << d.rows.Size() << " vs "
                                << f.rows.Size() << ", submissions " << d.submissions.size() << " vs "
                                << f.submissions.size() << ", digest equal " << (d.digest == f.digest);
        }
    }
}

// The same guard while renderers wait for a mesh or a material: they get it, are destroyed or are switched off, and the
// delta lane counts each of them.
TEST_F(ExtractionFastPathTest, StructuralDeltaMatchesTheFullLaneWhileRenderersWait)
{
    for (const uint32 seed : {11u, 29u, 47u, 83u, 131u})
    {
        const ParityRun delta = RunStructuralParity(m_Device, true, seed, ParityExtra::Waiting);
        const ParityRun full = RunStructuralParity(m_Device, false, seed, ParityExtra::Waiting);
        ASSERT_EQ(delta.frames.size(), full.frames.size());
        EXPECT_GT(delta.deltaFrames, 25u) << "a waiting renderer kept the frames on the full lane";
        for (size_t frame = 0; frame < delta.frames.size(); ++frame)
        {
            const LaneState& d = delta.frames[frame];
            const LaneState& f = full.frames[frame];
            ASSERT_TRUE(d == f) << "seed " << seed << " frame " << frame << ": rows equal "
                                << std::ranges::equal(d.rows, f.rows) << ", submissions " << d.submissions.size()
                                << " vs " << f.submissions.size() << ", digest equal " << (d.digest == f.digest);
        }
    }
}

// The same guard while a mesh that many parts draw is replaced, emptied, unregistered and registered again: the delta
// lane finds its rows by the mesh, and both lanes leave them prepared from the same upload.
TEST_F(ExtractionFastPathTest, StructuralDeltaMatchesTheFullLaneWhileAMeshChanges)
{
    for (const uint32 seed : {11u, 29u, 47u, 83u, 131u})
    {
        const ParityRun delta = RunStructuralParity(m_Device, true, seed, ParityExtra::MeshChanges);
        const ParityRun full = RunStructuralParity(m_Device, false, seed, ParityExtra::MeshChanges);
        ASSERT_EQ(delta.frames.size(), full.frames.size());
        EXPECT_GT(delta.deltaFrames, 25u) << "a changed mesh kept the frames on the full lane";
        for (size_t frame = 0; frame < delta.frames.size(); ++frame)
        {
            const LaneState& d = delta.frames[frame];
            const LaneState& f = full.frames[frame];
            ASSERT_TRUE(d == f) << "seed " << seed << " frame " << frame << ": rows equal "
                                << std::ranges::equal(d.rows, f.rows) << ", submissions " << d.submissions.size()
                                << " vs " << f.submissions.size() << ", digest equal " << (d.digest == f.digest);
        }
    }
}

// The same guard while renderers with a playing skeleton and with morph weights come and go: the delta lane adds them to
// the always-refresh subset, and the frames after it pose them.
TEST_F(ExtractionFastPathTest, StructuralDeltaMatchesTheFullLaneWhileAnimatedRenderersComeAndGo)
{
    for (const uint32 seed : {11u, 29u, 47u, 83u, 131u})
    {
        const ParityRun delta = RunStructuralParity(m_Device, true, seed, ParityExtra::Animated);
        const ParityRun full = RunStructuralParity(m_Device, false, seed, ParityExtra::Animated);
        ASSERT_EQ(delta.frames.size(), full.frames.size());
        EXPECT_GT(delta.deltaFrames, 25u) << "an animated renderer kept the frames on the full lane";
        for (size_t frame = 0; frame < delta.frames.size(); ++frame)
        {
            const LaneState& d = delta.frames[frame];
            const LaneState& f = full.frames[frame];
            ASSERT_TRUE(d == f) << "seed " << seed << " frame " << frame << ": rows equal "
                                << std::ranges::equal(d.rows, f.rows) << ", submissions " << d.submissions.size()
                                << " vs " << f.submissions.size() << ", digest equal " << (d.digest == f.digest);
        }
    }
}

namespace
{
// One full-lane submission: the GPUScene slot and the view it draws into.
struct SubmissionSlot
{
    uint32 InstanceIndex = 0;
    uint32 ViewId = 0;
    bool operator==(const SubmissionSlot&) const = default;
};

// The full lane's submissions after 2000 renderables spawn into a world that
// already drew 3000, with `pool` as the world's job system. The harness runs
// without the fast path, so the spawn frame takes the full lane (with it, a
// spawn takes the structural delta lane). 5000 records split into prepare
// chunks either way (four of 1250 run inline with no pool, five of 1000 on a
// four-worker pool), so both runs go through the apply's splice across chunk
// boundaries.
std::vector<SubmissionSlot> FullLaneSubmissionsAfterSpawn(Rendering::IDevice* device,
                                                          JobSystem::WorkStealingThreadPool* pool)
{
    ExtractionHarness h;
    if (!h.Initialize(device, false, pool))
        return {};
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    h.world->CreateBatchHandle(3000, MakeTransformAt(0.0f, 0.0f, 0.0f), mr);
    h.StepFrame();
    h.world->CreateBatchHandle(2000, MakeTransformAt(1.0f, 0.0f, 0.0f), mr);
    h.StepFrame();

    std::vector<SubmissionSlot> slots;
    for (const WorldSubmissionRecord& sub : h.extraction->GetSubmissionsForTest())
        slots.push_back(SubmissionSlot{sub.instanceIndex, sub.viewId});
    return slots;
}

void ExpectStrictlyIncreasingSlots(const std::vector<SubmissionSlot>& slots, const char* run)
{
    for (size_t i = 1; i < slots.size(); ++i)
        ASSERT_LT(slots[i - 1].InstanceIndex, slots[i].InstanceIndex)
            << run << ": submission " << i << " breaks slot order after a spawn";
}
} // namespace

// The full lane's submissions leave in record order, a new instance's in place
// beside its neighbours': after a spawn into a world that already drew, each
// instance is emitted once, in slot order, and a pooled prepare emits exactly
// what a serial one does.
TEST_F(ExtractionFastPathTest, FullLaneEmitsTheSameRecordOrderPooledAndSerial)
{
    const std::vector<SubmissionSlot> serial = FullLaneSubmissionsAfterSpawn(m_Device, nullptr);
    JobSystem::WorkStealingThreadPool pool(4);
    const std::vector<SubmissionSlot> pooled = FullLaneSubmissionsAfterSpawn(m_Device, &pool);

    ASSERT_EQ(serial.size(), 5000u);
    ASSERT_EQ(pooled.size(), 5000u);
    ExpectStrictlyIncreasingSlots(serial, "serial");
    ExpectStrictlyIncreasingSlots(pooled, "pooled");
    for (size_t i = 0; i < serial.size(); ++i)
        ASSERT_EQ(serial[i], pooled[i]) << "submission " << i << " differs between the serial and pooled prepare";
}

TEST_F(ExtractionFastPathTest, DespawnEscalatesAndDropsSubmissions)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity victim = h.SpawnRenderable(1.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const size_t subsBefore = h.extraction->GetSubmissionsForTest().size();
    ASSERT_EQ(subsBefore, 2u);

    h.world->DestroyEntity(victim.GetHandle());
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationStructuralChange,
              0u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    ASSERT_TRUE(h.PrimeToFastPath());
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u)
        << "fast frames must replay the rebuilt (shrunk) submission cache";
}

TEST_F(ExtractionFastPathTest, MeshRendererValueEditEscalatesViaProbe)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    auto* mgBefore = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mgBefore, nullptr);
    const uint32 flagsBefore =
        h.rs.GetGPUScene()->GetInstances()[mgBefore->instanceIndex].flags;
    ASSERT_NE(flagsBefore & 1u, 0u) << "a mesh casts by default";
    ASSERT_EQ(flagsBefore & Rendering::kInstanceFlagShadowsOnly, 0u);

    if (auto* mr = h.world->GetComponentForWrite<MeshRenderer>(e.GetHandle()))
        mr->shadowCasting = Components::ShadowCasting::ShadowsOnly;
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationProbeMeshRenderer,
              0u);
    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    const uint32 flagsAfter = h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].flags;
    EXPECT_NE(flagsAfter & Rendering::kInstanceFlagShadowsOnly, 0u)
        << "the full pass must fold the Shadow Casting edit into instance flags";
    EXPECT_NE(flagsAfter & 1u, 0u) << "a shadows-only mesh still casts";
    ASSERT_TRUE(h.PrimeToFastPath());
}

// A script switches a proxy to Shadows Only with ComponentType<MeshRenderer>.Set: a byte write of the
// whole component, with a GPU handle the script read earlier. The probe sees the stamped column, and
// the engine's GPU handle stays as the engine has it.
TEST_F(ExtractionFastPathTest, MeshRendererScriptWriteEscalatesViaProbeAndKeepsTheGpuHandle)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const MeshRenderer* bound = h.world->GetComponent<MeshRenderer>(e.GetHandle());
    ASSERT_NE(bound, nullptr);
    const uint64 engineHandle = bound->meshGpuHandleId;

    MeshRenderer script = *bound;
    script.meshGpuHandleId = engineHandle + 1;
    script.shadowCasting = Components::ShadowCasting::ShadowsOnly;
    ASSERT_TRUE(h.world->SetComponentBytesFromScriptImmediate(
        e.GetHandle(), ECS::GetComponentTypeId<MeshRenderer>(), &script, sizeof(script),
        ECS::ComponentFieldRegistry::GetScriptWriteRule(ECS::GetComponentTypeId<MeshRenderer>()).Ranges));
    h.StepFrame();

    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationProbeMeshRenderer, 0u);
    EXPECT_EQ(h.world->GetComponent<MeshRenderer>(e.GetHandle())->meshGpuHandleId, engineHandle);
    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_NE(h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].flags & Rendering::kInstanceFlagShadowsOnly, 0u);
}

// A GI emitter publishes a DDGI light only while it is drawn: set to Shadows Only, its instance
// loses the emitter bit, so the light of the object it stands in for is not added twice.
static uint32 InstanceFlagsOf(ExtractionHarness& h, const ECS::Entity& e)
{
    const auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    return mg ? h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].flags : 0u;
}

TEST_F(ExtractionFastPathTest, AShadowsOnlyEmitterIsNotAGIEmitter)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    e.Set(Components::GIEmitter{});
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_NE(InstanceFlagsOf(h, e) & Rendering::kInstanceFlagGIEmitter, 0u) << "the drawn emitter is a GI emitter";

    if (auto* mr = h.world->GetComponentForWrite<MeshRenderer>(e.GetHandle()))
        mr->shadowCasting = Components::ShadowCasting::ShadowsOnly;
    h.StepFrame();
    EXPECT_NE(InstanceFlagsOf(h, e) & Rendering::kInstanceFlagShadowsOnly, 0u);
    EXPECT_EQ(InstanceFlagsOf(h, e) & Rendering::kInstanceFlagGIEmitter, 0u);
}

TEST_F(ExtractionFastPathTest, OnlyRigidMeshesWithLocalBoundsUseTheTighterColorFrustum)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity rigid = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity missing = h.SpawnRenderable(1.0f, 0.0f, 0.0f);
    ECS::Entity animated = h.SpawnRenderable(2.0f, 0.0f, 0.0f);
    LocalBounds bounds{};
    bounds.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    rigid.Set(bounds);
    animated.Set(bounds);
    animated.Set(AnimatorRef{});
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    EXPECT_NE(InstanceFlagsOf(h, rigid) & Rendering::kInstanceFlagRigidBounds, 0u);
    EXPECT_EQ(InstanceFlagsOf(h, missing) & Rendering::kInstanceFlagRigidBounds, 0u);
    EXPECT_EQ(InstanceFlagsOf(h, animated) & Rendering::kInstanceFlagRigidBounds, 0u);
    rigid.Set(SkinnedMeshRenderer{});
    h.world->ProcessCommands();
    h.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(h, rigid) & Rendering::kInstanceFlagRigidBounds, 0u);
}

// DDGI probe classification reads bit 12 to tell a double-sided surface from a solid's boundary. Both
// lanes stamp it from the material: the full pass on the first frames, and the fast path's re-prepare of the
// always-refresh subset (an AnimatorRef carrier) on every fast frame.
TEST_F(ExtractionFastPathTest, TheDoubleSidedBitFollowsTheMaterialOnBothLanes)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    MaterialDocument doc{};
    doc.materialName = "FastPathDoubleSided";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    doc.doubleSided = true;
    const GUID doubleSidedGuid = FixedGuid(0x23);
    Material* doubleSided = h.rs.Materials().Registry().Register(doubleSidedGuid, doc);
    ASSERT_NE(doubleSided, nullptr);
    Material::TestFactory::SetGraphicsPipelineId(*doubleSided, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(*doubleSided, 0u);

    ECS::Entity singleEntity = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity doubleEntity = h.SpawnRenderable(2.0f, 0.0f, 0.0f);
    ECS::Entity doubleCarrier = h.SpawnRenderable(4.0f, 0.0f, 0.0f);
    h.world->GetComponentForWrite<MeshRenderer>(doubleEntity.GetHandle())->materialAssetGuid.Set(doubleSidedGuid);
    h.world->GetComponentForWrite<MeshRenderer>(doubleCarrier.GetHandle())->materialAssetGuid.Set(doubleSidedGuid);
    doubleCarrier.Set(AnimatorRef{});
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    EXPECT_EQ(InstanceFlagsOf(h, singleEntity) & Rendering::kInstanceFlagDoubleSided, 0u);
    EXPECT_NE(InstanceFlagsOf(h, doubleEntity) & Rendering::kInstanceFlagDoubleSided, 0u) << "full pass";
    EXPECT_NE(InstanceFlagsOf(h, doubleCarrier) & Rendering::kInstanceFlagDoubleSided, 0u);

    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u) << "the frame did not take the fast lane";
    EXPECT_NE(InstanceFlagsOf(h, doubleCarrier) & Rendering::kInstanceFlagDoubleSided, 0u) << "fast path re-prepare";
}

// GIEmitter.Active controls the DDGI emitter bit at spawn and on in-place writes in the fast path.
TEST_F(ExtractionFastPathTest, InactiveGIEmitterClearsFlagAndReactsToInPlaceToggle)
{
    ExtractionHarness harness;
    ASSERT_TRUE(harness.Initialize(m_Device, true));

    ECS::Entity inactiveEntity = harness.SpawnRenderable(0.0f, 0.0f, 0.0f);
    inactiveEntity.Set(Components::GIEmitter{.Active = false});
    ECS::Entity activeEntity = harness.SpawnRenderable(2.0f, 0.0f, 0.0f);
    activeEntity.Set(Components::GIEmitter{});

    ASSERT_TRUE(harness.PrimeToFastPath());
    EXPECT_EQ(InstanceFlagsOf(harness, inactiveEntity) & Rendering::kInstanceFlagGIEmitter, 0u);
    ASSERT_NE(InstanceFlagsOf(harness, activeEntity) & Rendering::kInstanceFlagGIEmitter, 0u);

    const uint64 digestActive = harness.rs.GetWorldRenderContentDigest(harness.worldId);
    if (auto* emitter = harness.world->GetComponentForWrite<Components::GIEmitter>(activeEntity.GetHandle()))
        emitter->Active = false;
    harness.StepFrame();
    EXPECT_EQ(harness.Stats().FastFrame, 0u);
    EXPECT_EQ(harness.Stats().DeltaFrame, 1u);
    EXPECT_NE(harness.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationProbeGIEmitter, 0u);
    EXPECT_EQ(InstanceFlagsOf(harness, activeEntity) & Rendering::kInstanceFlagGIEmitter, 0u);
    EXPECT_NE(harness.rs.GetWorldRenderContentDigest(harness.worldId), digestActive);

    ASSERT_TRUE(harness.PrimeToFastPath());
    activeEntity.Set(MakeTransformAt(3.0f, 0.0f, 0.0f));
    harness.StepFrame();
    EXPECT_EQ(harness.Stats().FastFrame, 1u);
    EXPECT_EQ(InstanceFlagsOf(harness, activeEntity) & Rendering::kInstanceFlagGIEmitter, 0u);

    if (auto* emitter = harness.world->GetComponentForWrite<Components::GIEmitter>(activeEntity.GetHandle()))
        emitter->Active = true;
    harness.StepFrame();
    EXPECT_EQ(harness.Stats().FastFrame, 0u);
    EXPECT_EQ(harness.Stats().DeltaFrame, 1u);
    EXPECT_NE(harness.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationProbeGIEmitter, 0u);
    EXPECT_NE(InstanceFlagsOf(harness, activeEntity) & Rendering::kInstanceFlagGIEmitter, 0u);
    EXPECT_EQ(harness.rs.GetWorldRenderContentDigest(harness.worldId), digestActive);

    activeEntity.SetEnabled<Components::GIEmitter>(false);
    harness.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(harness, activeEntity) & Rendering::kInstanceFlagGIEmitter, 0u);
}

// Always-refresh carriers keep the emitter bit cleared across fast frames when Active is false or GIEmitter is off.
TEST_F(ExtractionFastPathTest, SkinnedGIEmitterStaysOffOnFastFramesWhenInactiveOrDisabled)
{
    ExtractionHarness harness;
    ASSERT_TRUE(harness.Initialize(m_Device, true));

    ECS::Entity skinnedEntity = harness.SpawnRenderable(0.0f, 0.0f, 0.0f);
    skinnedEntity.Set(SkinnedMeshRenderer{});
    skinnedEntity.Set(Components::GIEmitter{});
    ASSERT_TRUE(harness.PrimeToFastPath());
    ASSERT_NE(InstanceFlagsOf(harness, skinnedEntity) & Rendering::kInstanceFlagGIEmitter, 0u);

    if (auto* emitter = harness.world->GetComponentForWrite<Components::GIEmitter>(skinnedEntity.GetHandle()))
        emitter->Active = false;
    harness.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(harness, skinnedEntity) & Rendering::kInstanceFlagGIEmitter, 0u);

    harness.StepFrame();
    EXPECT_EQ(harness.Stats().FastFrame, 1u);
    EXPECT_EQ(InstanceFlagsOf(harness, skinnedEntity) & Rendering::kInstanceFlagGIEmitter, 0u);

    if (auto* emitter = harness.world->GetComponentForWrite<Components::GIEmitter>(skinnedEntity.GetHandle()))
        emitter->Active = true;
    harness.StepFrame();
    ASSERT_NE(InstanceFlagsOf(harness, skinnedEntity) & Rendering::kInstanceFlagGIEmitter, 0u);

    skinnedEntity.SetEnabled<Components::GIEmitter>(false);
    harness.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(harness, skinnedEntity) & Rendering::kInstanceFlagGIEmitter, 0u);

    harness.StepFrame();
    EXPECT_EQ(harness.Stats().FastFrame, 1u);
    EXPECT_EQ(InstanceFlagsOf(harness, skinnedEntity) & Rendering::kInstanceFlagGIEmitter, 0u);
}

// Pending records retried on the delta lane evaluate GIEmitter.Active when their pipeline arrives.
TEST_F(ExtractionFastPathTest, PendingRetryHonorsGIEmitterActiveFlag)
{
    ExtractionHarness harness;
    ASSERT_TRUE(harness.Initialize(m_Device, true));

    const GUID compilingGuid = FixedGuid(0x7E);
    Material* compilingMaterial = RegisterMaterialWithoutPipeline(harness, compilingGuid);
    ASSERT_NE(compilingMaterial, nullptr);

    ECS::Entity pendingInactive = harness.world->Create();
    pendingInactive.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    pendingInactive.Set(RendererWithMaterial(harness, compilingGuid));
    pendingInactive.Set(Components::GIEmitter{.Active = false});

    ECS::Entity pendingActive = harness.world->Create();
    pendingActive.Set(MakeTransformAt(2.0f, 0.0f, 0.0f));
    pendingActive.Set(RendererWithMaterial(harness, compilingGuid));
    pendingActive.Set(Components::GIEmitter{.Active = true});

    harness.StepFrame();
    harness.StepFrame();
    ASSERT_EQ(harness.Stats().PendingPipeline, 2u);

    Material::TestFactory::SetGraphicsPipelineId(*compilingMaterial, Rendering::GraphicsPipelineId{1u});
    harness.StepFrame();
    EXPECT_EQ(harness.Stats().DeltaFrame, 1u);
    EXPECT_EQ(harness.Stats().PendingPipeline, 0u);
    EXPECT_EQ(InstanceFlagsOf(harness, pendingInactive) & Rendering::kInstanceFlagGIEmitter, 0u);
    EXPECT_NE(InstanceFlagsOf(harness, pendingActive) & Rendering::kInstanceFlagGIEmitter, 0u);
}

// The Scene View eye reaches the instance as bit 8 through the structural change its tag makes, for
// the entity's own eye and for the derived one alike, and leaves the other bits alone: the cast bit
// stays for the views that still draw it. Showing it again clears the bit.
TEST_F(ExtractionFastPathTest, TheSceneViewEyeSetsAndClearsTheEditorHiddenBit)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity own = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity inherited = h.SpawnRenderable(2.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint32 shownFlags = InstanceFlagsOf(h, own);
    ASSERT_EQ(shownFlags & Rendering::kInstanceFlagEditorHidden, 0u);

    h.world->AddComponentImmediate<Components::SceneViewHidden>(own.GetHandle(), {});
    h.world->AddComponentImmediate<Components::SceneViewHiddenInHierarchy>(inherited.GetHandle(), {});
    h.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(h, own), shownFlags | Rendering::kInstanceFlagEditorHidden);
    EXPECT_NE(InstanceFlagsOf(h, inherited) & Rendering::kInstanceFlagEditorHidden, 0u);

    h.world->RemoveComponentImmediate<Components::SceneViewHidden>(own.GetHandle());
    h.world->RemoveComponentImmediate<Components::SceneViewHiddenInHierarchy>(inherited.GetHandle());
    h.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(h, own), shownFlags);
    EXPECT_EQ(InstanceFlagsOf(h, inherited) & Rendering::kInstanceFlagEditorHidden, 0u);
}

TEST_F(ExtractionFastPathTest, LayerOnlyChangesPublishPayloadAndInvalidateShadows)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    auto actor = h.SpawnRenderable(0, 0, 0);
    auto sibling = h.SpawnRenderable(1, 0, 0);
    ASSERT_TRUE(h.PrimeToFastPath());
    const auto slot = h.world->GetComponent<MeshGPUData>(actor.GetHandle())->instanceIndex;
    const auto siblingSlot = h.world->GetComponent<MeshGPUData>(sibling.GetHandle())->instanceIndex;
    const auto original = h.rs.GetGPUScene()->GetInstances()[slot];
    const auto epoch = h.rs.ReadShadowCasterContentVersion(h.worldId);
    h.world->GetComponentForWrite<MeshRenderer>(actor.GetHandle())->RenderLayers = GameEngine::Rendering::RenderLayerMask::None();
    h.StepFrame();
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].renderLayerMask, 0u);
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[siblingSlot].renderLayerMask, 1u);
    EXPECT_GT(h.rs.ReadShadowCasterContentVersion(h.worldId), epoch);
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].normalMatrixCol0.x, original.normalMatrixCol0.x);
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].normalMatrixCol0.y, original.normalMatrixCol0.y);
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].normalMatrixCol0.z, original.normalMatrixCol0.z);
    ASSERT_TRUE(h.PrimeToFastPath());
    actor.Set(MakeTransformAt(.5f, 0, 0));
    h.StepFrame();
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].renderLayerMask, 0u)
        << "transform feed must retain the authored mask";
    h.world->GetComponentForWrite<MeshRenderer>(actor.GetHandle())->RenderLayers = GameEngine::Rendering::RenderLayerMask::FromLayer(31);
    h.rs.Views().SetViewRenderLayerMask(h.viewId, GameEngine::Rendering::RenderLayerMask{0x80000000u});
    h.StepFrame();
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].renderLayerMask, 0x80000000u);
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest()[0].instanceIndex, slot);
}

// A renderer whose layers miss every view's is drawn by none of them. Moving it to another layer is a
// write into its MeshRenderer: the entity keeps its archetype, and the next frame puts the new layers in
// its GPU instance word.
TEST_F(ExtractionFastPathTest, RendererOutsideTheViewLayersEmitsNoSubmissionAndALayerEditKeepsTheArchetype)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    auto actor = h.SpawnRenderable(0, 0, 0);
    h.SpawnRenderable(1, 0, 0);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 2u);
    const ECS::Archetype* archetype = h.world->GetEntityArchetype(actor.GetHandle());
    ASSERT_NE(archetype, nullptr);

    h.world->GetComponentForWrite<MeshRenderer>(actor.GetHandle())->RenderLayers =
        GameEngine::Rendering::RenderLayerMask::FromLayer(2);
    h.StepFrame();

    EXPECT_EQ(h.world->GetEntityArchetype(actor.GetHandle()), archetype) << "a layer edit never moves the entity";
    const auto slot = h.world->GetComponent<MeshGPUData>(actor.GetHandle())->instanceIndex;
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].renderLayerMask, 1u << 2);
    const auto& subs = h.extraction->GetSubmissionsForTest();
    ASSERT_EQ(subs.size(), 1u) << "the view draws layer 0 only, so the renderer on layer 2 has no submission";
    EXPECT_NE(subs[0].instanceIndex, slot);
}

// A view on no layer gets no submission but is still extracted this frame, so its controller presents its
// clear and sky instead of holding its last image while it waits for an extraction that never comes.
TEST_F(ExtractionFastPathTest, AViewOnNoLayerIsExtractedWithNoSubmission)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0, 0, 0);
    h.rs.Views().SetViewRenderLayerMask(h.viewId, GameEngine::Rendering::RenderLayerMask::None());
    h.StepFrame();

    EXPECT_TRUE(h.extraction->GetSubmissionsForTest().empty());
    EXPECT_TRUE(h.rs.Views().IsViewExtractionCurrent(h.viewId))
        << "the view on no layer was extracted this frame";
}

// The host declares its game view in its render step, after extraction. The frame that resumes the
// camera still extracts the world for the view, so the view does not draw an empty world.
TEST_F(ExtractionFastPathTest, AGameViewIsExtractedOnTheFrameItsCameraResumes)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0, 0, 0);
    ECS::Entity cameraEntity = h.world->Create();
    cameraEntity.Set(MakeTransformAt(0, 0, -5));
    Components::Camera camera{};
    camera.WorldDrawingPaused = true;
    cameraEntity.Set(camera);
    h.world->ProcessCommands();
    const std::optional<Engine::Renderer::Camera> pausedCamera = FindActiveCamera(*h.world);
    ASSERT_TRUE(pausedCamera.has_value());
    DeclareGameCameraView(h.rs.Views(), h.viewId, &*pausedCamera);
    h.StepFrame();
    ASSERT_TRUE(h.extraction->GetSubmissionsForTest().empty()) << "a paused view is extracted with no submission";

    h.world->GetComponentForWrite<Components::Camera>(cameraEntity.GetHandle())->WorldDrawingPaused = false;
    h.StepFrame();
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u)
        << "the frame that resumes the camera extracts the renderable for the view";
}

TEST_F(ExtractionFastPathTest, LayerPayloadRecoversAnOutOfRangeDerivedSlot)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    auto actor = h.SpawnRenderable(0, 0, 0);
    MeshGPUData stale{};
    stale.instanceIndex = 64;
    actor.Set(stale);
    h.world->GetComponentForWrite<MeshRenderer>(actor.GetHandle())->RenderLayers = GameEngine::Rendering::RenderLayerMask::None();
    h.StepFrame();
    const auto* gpu = h.world->GetComponent<MeshGPUData>(actor.GetHandle());
    ASSERT_NE(gpu, nullptr);
    ASSERT_LT(gpu->instanceIndex, h.rs.GetGPUScene()->GetInstances().size());
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[gpu->instanceIndex].renderLayerMask, 0u);
}

TEST_F(ExtractionFastPathTest, LocalBoundsEditEscalatesViaProbe)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    LocalBounds lb{};
    lb.Box.center = {0.0f, 0.0f, 0.0f};
    lb.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    e.Set(lb);
    ASSERT_TRUE(h.PrimeToFastPath());

    auto* mgBefore = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mgBefore, nullptr);
    const float radiusBefore =
        h.rs.GetGPUScene()->GetInstances()[mgBefore->instanceIndex].boundingRadius;

    if (auto* b = h.world->GetComponentForWrite<LocalBounds>(e.GetHandle()))
        b->Box.halfExtents.x = 4.0f;
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationProbeLocalBounds,
              0u);
    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_GT(h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].boundingRadius,
              radiusBefore);
    ASSERT_TRUE(h.PrimeToFastPath());
}

TEST_F(ExtractionFastPathTest, LodGroupBiasEditEscalatesViaProbe)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    e.Set(LODGroup{});
    ASSERT_TRUE(h.PrimeToFastPath());

    if (auto* lod = h.world->GetComponentForWrite<LODGroup>(e.GetHandle()))
        lod->Bias = 2.0f;
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationProbeLodGroup,
              0u);
    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_FLOAT_EQ(h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].lodBias, 2.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
}

TEST_F(ExtractionFastPathTest, FirstFrameEscalatesViaUnprimedCaches)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationCachesUnprimed,
              0u)
        << "the very first frame must run the full lane to prime the caches (E11)";
}

TEST_F(ExtractionFastPathTest, DisabledTagRoundTripEscalatesAndTombstones)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    const uint32 slot = mg->instanceIndex;

    h.world->AddComponentImmediate<ECS::Disabled>(e.GetHandle(), ECS::Disabled{});
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationStructuralChange,
              0u);
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].meshIndex, 0xFFFFFFFFu)
        << "the escalated frame's CLEANUP must tombstone the disabled instance";

    h.world->RemoveComponentImmediate<ECS::Disabled>(e.GetHandle());
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.rs.GetGPUScene()->GetInstances()[slot].meshIndex, 0xFFFFFFFFu)
        << "re-enabling must repaint the kept slot";
    ASSERT_TRUE(h.PrimeToFastPath());
}

namespace
{
// The rows that the GPU draws: a free or hidden slot names no mesh.
uint32 DrawnRows(const ExtractionHarness& h)
{
    return static_cast<uint32>(std::ranges::count_if(h.rs.GetGPUScene()->GetInstances(), [](const GPUInstance& row)
                                                     { return row.meshIndex != 0xFFFFFFFFu; }));
}

MeshGPUHandle RegisterSecondMesh(ExtractionHarness& h)
{
    Mesh mesh{};
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = 2.0f;
    v1.Position[0] = -2.0f;
    v2.Position[0] = 2.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    return h.rs.GetMeshGPURegistry().RegisterSubmesh(MeshGPUKey{FixedGuid(0x36), 0}, mesh);
}
} // namespace

// A renderer that loses its model draws nothing, on the pass of the changed records and on the full pass. With its
// model back it draws again, without motion.
TEST_F(ExtractionFastPathTest, ARendererThatLosesItsModelIsNoLongerDrawn)
{
    for (const bool changedRecordsPass : {true, false})
    {
        SCOPED_TRACE(changedRecordsPass ? "changed records" : "full pass");
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, changedRecordsPass));
        const EntityHandle cleared = h.SpawnRenderable(3.0f, 0.0f, 0.0f).GetHandle();
        h.SpawnRenderable(1.0f, 0.0f, 0.0f);
        for (int frame = 0; frame < 4; ++frame)
            h.StepFrame();
        ASSERT_EQ(DrawnRows(h), 2u);

        // The undo of an added model writes the renderer alone: the MeshGPUData stays as it was.
        h.world->GetComponentForWrite<MeshRenderer>(cleared)->meshGpuHandleId = 0u;
        h.StepFrame();
        EXPECT_EQ(h.Stats().DeltaFrame, changedRecordsPass ? 1u : 0u);
        EXPECT_EQ(DrawnRows(h), 1u) << "the renderer without a model is still drawn";
        EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
        if (changedRecordsPass)
        {
            ASSERT_TRUE(h.PrimeToFastPath()) << "a renderer without a model must not hold up the fast frames";
            h.SpawnRenderable(5.0f, 0.0f, 0.0f);
            h.StepFrame();
            EXPECT_EQ(h.Stats().DeltaFrame, 1u) << "nor the pass of the changed records";
            EXPECT_EQ(DrawnRows(h), 2u);
        }

        const uint32 drawnBefore = DrawnRows(h);
        h.world->GetComponentForWrite<MeshRenderer>(cleared)->meshGpuHandleId = static_cast<uint64>(h.meshHandle);
        h.StepFrame();
        EXPECT_EQ(DrawnRows(h), drawnBefore + 1u);
        const uint32 slot = h.world->GetComponent<MeshGPUData>(cleared)->instanceIndex;
        ASSERT_LT(slot, h.rs.GetGPUScene()->GetInstances().size());
        const GPUInstance& row = h.rs.GetGPUScene()->GetInstances()[slot];
        EXPECT_EQ(std::memcmp(row.prevTransform.Data(), row.transform.Data(), sizeof(float) * 16), 0);
    }
}

// The Inspector writes a new MeshGPUData when the model of a renderer is cleared or changed, so no component names the
// old row. The next pass releases it, also when the entity is destroyed before that pass and when the row was hidden. A
// renderer that waits for its mesh, and one that leaves in the same frame, do not hide the row that is too many.
TEST_F(ExtractionFastPathTest, ANewMeshGpuDataOverTheOldOneLeavesNoRowBehind)
{
    enum class Edit
    {
        ClearModel,
        ChangeModel,
        ChangeModelOfHiddenRow,
        ClearModelAndDestroy
    };
    for (const bool requestFullPass : {false, true})
        for (const Edit edit : {Edit::ClearModel, Edit::ChangeModel, Edit::ChangeModelOfHiddenRow,
                                Edit::ClearModelAndDestroy})
        {
            SCOPED_TRACE(testing::Message() << "full pass " << requestFullPass << ", edit " << static_cast<int>(edit));
            ExtractionHarness h;
            ASSERT_TRUE(h.Initialize(m_Device, true));
            g_ReleaseScene = h.rs.GetGPUScene();
            h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
            const MeshGPUHandle second = RegisterSecondMesh(h);
            ASSERT_TRUE(second.IsValid());
            const std::vector<EntityHandle> waiting =
                h.world->CreateBatchHandle(2, MakeTransformAt(2.0f, 0.0f, 0.0f), MeshRenderer{});
            const EntityHandle edited = h.SpawnRenderable(0.0f, 0.0f, 0.0f).GetHandle();
            const EntityHandle other = h.SpawnRenderable(1.0f, 0.0f, 0.0f).GetHandle();
            ASSERT_TRUE(h.PrimeToFastPath());
            ASSERT_EQ(DrawnRows(h), 2u);
            const uint32 otherSlot = h.world->GetComponent<MeshGPUData>(other)->instanceIndex;
            if (edit == Edit::ChangeModelOfHiddenRow)
            {
                h.world->GetComponentForWrite<MeshRenderer>(edited)->meshGpuHandleId = 0u;
                h.StepFrame();
            }

            const bool changesModel = edit == Edit::ChangeModel || edit == Edit::ChangeModelOfHiddenRow;
            h.world->GetComponentForWrite<MeshRenderer>(edited)->meshGpuHandleId =
                changesModel ? static_cast<uint64>(second) : 0u;
            h.world->AddComponentImmediate(edited, MeshGPUData{});
            if (edit == Edit::ClearModelAndDestroy)
                h.world->DestroyEntityImmediate(edited);
            h.world->DestroyEntityImmediate(waiting[1]);
            if (requestFullPass)
                h.extraction->RequestFullExtractionNextFrame();
            h.StepFrame();

            EXPECT_EQ(DrawnRows(h), changesModel ? 2u : 1u) << "the old row is still drawn";
            EXPECT_EQ(h.world->GetComponent<MeshGPUData>(other)->instanceIndex, otherSlot);
            if (changesModel)
            {
                EXPECT_EQ(h.rs.GetGPUScene()->GetInstances().size(), 2u) << "the old slot was not used again";
                const uint32 slot = h.world->GetComponent<MeshGPUData>(edited)->instanceIndex;
                ASSERT_LT(slot, h.rs.GetGPUScene()->GetInstances().size());
                EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].meshIndex,
                          h.rs.GetMeshGPURegistry().Find(second)->gpuMeshIndex);
            }
            g_ReleaseScene = nullptr;
        }
}

// The search for rows that no component names leaves two kinds of row alone: one that another owner put in a slot freed
// since the last pass, and those of another world that the same system extracted before.
TEST_F(ExtractionFastPathTest, ARowOfAnotherOwnerStaysWhenNoComponentNamesIt)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    GPUScene& scene = *h.rs.GetGPUScene();
    g_ReleaseScene = &scene;
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    const EntityHandle first = h.SpawnRenderable(0.0f, 0.0f, 0.0f).GetHandle();
    h.SpawnRenderable(1.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint32 slot = h.world->GetComponent<MeshGPUData>(first)->instanceIndex;
    ASSERT_LT(slot, scene.GetInstances().size());

    const GPUInstance row = scene.GetInstances()[slot];
    h.world->DestroyEntityImmediate(first);
    ASSERT_EQ(scene.AddInstance(row), slot) << "premise: the other owner gets the freed slot";
    h.extraction->RequestFullExtractionNextFrame();
    h.StepFrame();
    EXPECT_EQ(DrawnRows(h), 2u) << "the row of the other owner was released";

    World second;
    const ViewId secondView = h.rs.Views().AllocateView("SecondWorldView", h.cameraId);
    h.rs.Views().SetViewWorldId(secondView, second.GetWorldId());
    h.rs.Views().SetViewRenderLayerMask(secondView, GameEngine::Rendering::RenderLayerMask::Default());
    h.extraction->Update(second, kDt);
    EXPECT_EQ(DrawnRows(h), 2u) << "the pass of a second world released a row of the first one";
    h.rs.Views().ReleaseView(secondView);
    g_ReleaseScene = nullptr;
}

TEST_F(ExtractionFastPathTest, MeshReloadEventEscalatesAndTheSentinelRowWaits)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    // In-place valid -> sentinel re-register (empty content) is a mesh change
    // -> E6 escalates this frame; the sentinel row then holds E8 until the mesh
    // is GPU-resident again (T16 b/c wiring).
    h.rs.GetMeshGPURegistry().RegisterSubmesh({FixedGuid(0x11), 0}, Mesh{});
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationMeshReload,
              0u);
    EXPECT_GT(h.Stats().PendingSentinelIndex, 0u);

    // A renderer that waits costs nothing until its mesh is GPU-resident.
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_GT(h.Stats().PendingSentinelIndex, 0u);

    // Restore geometry: sentinel -> valid is the streaming-in shape; the next
    // pass renders it, pending drains, fast path resumes.
    Mesh mesh{};
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = 1.0f;
    v1.Position[0] = -1.0f;
    v2.Position[0] = 1.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    h.rs.GetMeshGPURegistry().RegisterSubmesh({FixedGuid(0x11), 0}, mesh);
    ASSERT_TRUE(h.PrimeToFastPath());
    EXPECT_EQ(h.Stats().PendingSentinelIndex, 0u);
}

// A renderer that waits is prepared by no pass, so its row stays as the last pass left it: a move does not patch it.
TEST_F(ExtractionFastPathTest, ARendererThatMovesWhileItWaitsKeepsItsRow)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const EntityHandle waiting = h.SpawnRenderable(1.0f, 0.0f, 0.0f).GetHandle();
    const EntityHandle drawn = h.SpawnRenderable(2.0f, 0.0f, 0.0f).GetHandle();
    ASSERT_TRUE(h.PrimeToFastPath());
    const auto rowX = [&h](EntityHandle e)
    {
        const uint32 slot = h.world->GetComponent<MeshGPUData>(e)->instanceIndex;
        return h.rs.GetGPUScene()->GetInstances()[slot].transform.Data()[12];
    };

    const GUID arrivingGuid = FixedGuid(0x5D);
    h.world->GetComponentForWrite<MeshRenderer>(waiting)->materialAssetGuid.Set(arrivingGuid);
    h.StepFrame();
    ASSERT_EQ(h.Stats().PendingMaterialLoad, 1u);
    *h.world->GetComponentForWrite<Transform>(waiting) = MakeTransformAt(5.0f, 0.0f, 0.0f);
    *h.world->GetComponentForWrite<Transform>(drawn) = MakeTransformAt(6.0f, 0.0f, 0.0f);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_FLOAT_EQ(rowX(waiting), 1.0f);
    EXPECT_FLOAT_EQ(rowX(drawn), 6.0f);
    // The debug check that each row has the pose of its renderer reads the rows once in this many frames.
    constexpr int kFramesOfOneCheck = 256;
    uint32 reasons = 0;
    for (int frame = 0; frame <= kFramesOfOneCheck; ++frame)
    {
        h.StepFrame();
        reasons |= h.Stats().EscalationReasonBits;
    }
    EXPECT_EQ(reasons, 0u) << "the row of a renderer that waits is not an error";

    Material* const arriving = RegisterMaterialWithoutPipeline(h, arrivingGuid);
    ASSERT_NE(arriving, nullptr);
    Material::TestFactory::SetGraphicsPipelineId(*arriving, Rendering::GraphicsPipelineId{1u});
    h.StepFrame();
    EXPECT_FLOAT_EQ(rowX(waiting), 5.0f) << "the pass that draws it again takes its new pose";
}

TEST_F(ExtractionFastPathTest, UnregisterSubmeshEventEscalates)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);

    // Second mesh, second entity: unregistering it must escalate as a mesh
    // change (E6); without it, cached submissions keep referencing a freed GPU
    // row a later AddMesh can recycle.
    Mesh mesh{};
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = 2.0f;
    v1.Position[0] = -2.0f;
    v2.Position[0] = 2.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    const MeshGPUKey key{FixedGuid(0x33), 0};
    const MeshGPUHandle second = h.rs.GetMeshGPURegistry().RegisterSubmesh(key, mesh);
    ASSERT_TRUE(second.IsValid());

    ECS::Entity e = h.world->Create();
    e.Set(MakeTransformAt(3.0f, 0.0f, 0.0f));
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(second);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    e.Set(mr);
    h.world->ProcessCommands();

    ASSERT_TRUE(h.PrimeToFastPath());

    h.rs.GetMeshGPURegistry().UnregisterSubmesh(key);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationMeshReload,
              0u);
}

namespace
{
MaterialDocument PlainMaterialDocument(const char* name)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    return doc;
}

// A material registered through the material system whose pipeline is valid, as after a synchronous compile.
Material* RegisterDrawableMaterial(ExtractionHarness& h, const GUID& guid, const MaterialDocument& doc)
{
    Material* material = h.rs.Materials().RegisterMaterialFromDocument(guid, doc);
    if (material && !material->GetGraphicsPipelineId().IsValid())
        Material::TestFactory::SetGraphicsPipelineId(*material, Rendering::GraphicsPipelineId{1u});
    return material;
}

constexpr uint32 kDepthClassFlagBits =
    GameEngine::Rendering::kInstanceFlagDepthMaterialDependent | GameEngine::Rendering::kInstanceFlagDepthDoubleSided;
} // namespace

// No drawn record can have read a material that was not registered, so its registration leaves the next frame on
// the fast path, whatever the number of renderables, and no light refreshes its cached shadow.
TEST_F(ExtractionFastPathTest, AMaterialNoRecordDrawsRegistersWithoutAPass)
{
    for (const uint32 count : {64u, 2000u})
    {
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        h.world->CreateBatchHandle(count, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
        ASSERT_TRUE(h.PrimeToFastPath());
        const uint64_t casterVersion = h.rs.ReadShadowCasterContentVersion(h.worldId);

        ASSERT_NE(h.rs.Materials().RegisterMaterialFromDocument(FixedGuid(0x44), PlainMaterialDocument("Unused")),
                  nullptr);
        h.StepFrame();
        EXPECT_EQ(h.Stats().FastFrame, 1u) << count << " renderables: escalation bits "
                                           << h.Stats().EscalationReasonBits << ", records walked "
                                           << h.Stats().RecordCount;
        EXPECT_EQ(h.Stats().EscalationReasonBits, 0u) << count << " renderables";
        EXPECT_EQ(h.rs.ReadShadowCasterContentVersion(h.worldId), casterVersion)
            << count << " renderables: the registration posted a shadow caster change";
    }
}

// The registration of a material that records wait for prepares only those records, and they draw it.
TEST_F(ExtractionFastPathTest, AMaterialThatRecordsWaitForPreparesOnlyThoseRecords)
{
    for (const uint32 count : {64u, 2000u})
    {
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        h.world->CreateBatchHandle(count, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
        const EntityHandle waiting =
            h.world->CreateBatchHandle(1, MakeTransformAt(1.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x45)))[0];
        h.StepFrame();
        h.StepFrame();
        h.StepFrame();
        ASSERT_EQ(h.Stats().PendingMaterialLoad, 1u);
        ASSERT_EQ(h.Stats().FastFrame, 1u);

        ASSERT_NE(RegisterDrawableMaterial(h, FixedGuid(0x45), PlainMaterialDocument("Awaited")), nullptr);
        h.StepFrame();
        EXPECT_EQ(h.Stats().DeltaFrame, 1u) << count << " renderables: escalation bits "
                                            << h.Stats().EscalationReasonBits << ", records walked "
                                            << RecordsWalked(h);
        EXPECT_EQ(RecordsWalked(h), 1u) << count << " renderables";
        EXPECT_EQ(h.Stats().PendingMaterialLoad, 0u);
        EXPECT_NE(h.world->GetComponent<MeshGPUData>(waiting)->instanceIndex, 0xFFFFFFFFu);
        const auto& submissions = h.extraction->GetSubmissionsForTest();
        EXPECT_EQ(submissions.size(), static_cast<size_t>(count) + 1u);
        EXPECT_EQ(std::count_if(submissions.begin(), submissions.end(),
                                [](const auto& sub) { return sub.material && sub.material->GetGuid() == FixedGuid(0x45); }),
                  1);
    }
}

// A material that records draw, registered again with a new depth class, re-flags those records through a full pass.
TEST_F(ExtractionFastPathTest, AnInUseMaterialRegisteredWithANewDepthClassReflagsItsRecords)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    MaterialDocument doc = PlainMaterialDocument("InUse");
    Material* inUse = RegisterDrawableMaterial(h, FixedGuid(0x47), doc);
    ASSERT_NE(inUse, nullptr);
    const ECS::Entity drawn(
        h.world.get(),
        h.world->CreateBatchHandle(1, MakeTransformAt(0.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x47)))[0]);
    h.world->CreateBatchHandle(64, MakeTransformAt(1.0f, 0.0f, 0.0f), HarnessRenderer(h));
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_EQ(InstanceFlagsOf(h, drawn) & kDepthClassFlagBits,
              GameEngine::Rendering::DepthClassInstanceFlagBits(MaterialDepthClass::EligibleSingleSided));

    doc.doubleSided = true;
    ASSERT_EQ(RegisterDrawableMaterial(h, FixedGuid(0x47), doc), inUse) << "a registration again keeps the material";
    ASSERT_EQ(h.rs.Materials().GetMaterialDepthClass(inUse->GetGpuSceneMaterialIndex()),
              MaterialDepthClass::EligibleDoubleSided);
    h.StepFrame();
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationMaterialDrawnState, 0u);
    EXPECT_EQ(InstanceFlagsOf(h, drawn) & kDepthClassFlagBits,
              GameEngine::Rendering::DepthClassInstanceFlagBits(MaterialDepthClass::EligibleDoubleSided))
        << "the record draws the depth class its material had before";
}

// Mask and Blend share a depth class, so only the sorted-transparent bit carries the change of an in-use material.
TEST_F(ExtractionFastPathTest, AnInUseMaskMaterialRegisteredAsBlendSortsItsRecords)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    MaterialDocument doc = PlainMaterialDocument("MaskThenBlend");
    doc.alphaMode = MaterialAlphaMode::Mask;
    Material* inUse = RegisterDrawableMaterial(h, FixedGuid(0x49), doc);
    ASSERT_NE(inUse, nullptr);
    ASSERT_EQ(inUse->GetAlphaMode(), MaterialAlphaMode::Mask);
    const ECS::Entity drawn(
        h.world.get(),
        h.world->CreateBatchHandle(1, MakeTransformAt(0.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x49)))[0]);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_EQ(InstanceFlagsOf(h, drawn) & Rendering::kInstanceFlagSortedTransparent, 0u);

    doc.alphaMode = MaterialAlphaMode::Blend;
    ASSERT_EQ(RegisterDrawableMaterial(h, FixedGuid(0x49), doc), inUse);
    ASSERT_TRUE(IsOrderDependentBlendMaterial(*inUse));
    ASSERT_EQ(h.rs.Materials().GetMaterialDepthClass(inUse->GetGpuSceneMaterialIndex()),
              MaterialDepthClass::MaterialDependent)
        << "the depth class cannot carry the change";
    h.StepFrame();
    EXPECT_NE(InstanceFlagsOf(h, drawn) & Rendering::kInstanceFlagSortedTransparent, 0u)
        << "the record keeps drawing on the opaque path";
}

// The transmissive bit follows the material's Transmission keyword, on and off. A Mask material keeps its depth
// class when it turns transmissive, so only the bit carries the change of an in-use material to its records.
TEST_F(ExtractionFastPathTest, AnInUseMaterialThatTurnsTransmissiveMarksItsRecordsTransmissive)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    MaterialDocument doc = PlainMaterialDocument("MaskThenGlass");
    doc.alphaMode = MaterialAlphaMode::Mask;
    Material* inUse = RegisterDrawableMaterial(h, FixedGuid(0x4B), doc);
    ASSERT_NE(inUse, nullptr);
    ASSERT_EQ(h.rs.Materials().GetMaterialDepthClass(inUse->GetGpuSceneMaterialIndex()),
              MaterialDepthClass::MaterialDependent);
    const ECS::Entity drawn(
        h.world.get(),
        h.world->CreateBatchHandle(1, MakeTransformAt(0.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x4B)))[0]);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_EQ(InstanceFlagsOf(h, drawn) & Rendering::kInstanceFlagTransmissive, 0u);

    doc.properties["enableTransmission"] = true;
    ASSERT_EQ(RegisterDrawableMaterial(h, FixedGuid(0x4B), doc), inUse);
    ASSERT_TRUE(IsTransmissiveMaterial(*inUse));
    ASSERT_EQ(h.rs.Materials().GetMaterialDepthClass(inUse->GetGpuSceneMaterialIndex()),
              MaterialDepthClass::MaterialDependent)
        << "the depth class cannot carry the change";
    h.StepFrame();
    EXPECT_NE(InstanceFlagsOf(h, drawn) & Rendering::kInstanceFlagTransmissive, 0u)
        << "the record of a glass material is not transmissive";

    doc.properties["enableTransmission"] = false;
    ASSERT_EQ(RegisterDrawableMaterial(h, FixedGuid(0x4B), doc), inUse);
    ASSERT_FALSE(IsTransmissiveMaterial(*inUse));
    h.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(h, drawn) & Rendering::kInstanceFlagTransmissive, 0u)
        << "the record keeps the transmissive bit after its material stops being glass";
}

// The double-sided bit follows the material, on and off. A Mask material keeps its depth class when it turns
// double-sided, so only the bit carries the change of an in-use material to its records.
TEST_F(ExtractionFastPathTest, AnInUseMaskMaterialThatTurnsDoubleSidedMarksItsRecordsDoubleSided)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    MaterialDocument doc = PlainMaterialDocument("MaskThenDoubleSided");
    doc.alphaMode = MaterialAlphaMode::Mask;
    Material* inUse = RegisterDrawableMaterial(h, FixedGuid(0x4D), doc);
    ASSERT_NE(inUse, nullptr);
    const ECS::Entity drawn(
        h.world.get(),
        h.world->CreateBatchHandle(1, MakeTransformAt(0.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x4D)))[0]);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_EQ(InstanceFlagsOf(h, drawn) & Rendering::kInstanceFlagDoubleSided, 0u);

    doc.doubleSided = true;
    ASSERT_EQ(RegisterDrawableMaterial(h, FixedGuid(0x4D), doc), inUse);
    ASSERT_TRUE(inUse->IsDoubleSided());
    ASSERT_EQ(h.rs.Materials().GetMaterialDepthClass(inUse->GetGpuSceneMaterialIndex()),
              MaterialDepthClass::MaterialDependent)
        << "the depth class cannot carry the change";
    h.StepFrame();
    EXPECT_NE(InstanceFlagsOf(h, drawn) & Rendering::kInstanceFlagDoubleSided, 0u)
        << "the record of a double-sided material is not double-sided";

    doc.doubleSided = false;
    ASSERT_EQ(RegisterDrawableMaterial(h, FixedGuid(0x4D), doc), inUse);
    ASSERT_FALSE(inUse->IsDoubleSided());
    h.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(h, drawn) & Rendering::kInstanceFlagDoubleSided, 0u)
        << "the record keeps the double-sided bit after its material draws one face";
}

namespace
{
// A position-only modifier that moves a vertex by at most |windStrength.xyz| meters.
constexpr std::string_view kScaledWindModifier = R"(// @deformationEnvelope 1.0 scaledBy=windStrength
vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return position + Mat.uParams1.xyz * sin(inst.deformationTimeSeconds);
}
)";

// A temporary project root that holds the scaled wind modifier. It is removed when it goes out of scope.
struct ScaledWindProject
{
    explicit ScaledWindProject(std::string_view name)
        : Root(std::filesystem::temp_directory_path() / (std::string(name) + GUID::Generate().ToString()))
    {
        std::filesystem::create_directories(Root);
        std::ofstream out(Root / "scaled_wind.glsl", std::ios::binary | std::ios::trunc);
        out << kScaledWindModifier;
        out.close();
        NotifyShaderSourcesChanged();
    }
    ~ScaledWindProject()
    {
        std::error_code ec;
        std::filesystem::remove_all(Root, ec);
    }
    ScaledWindProject(const ScaledWindProject&) = delete;
    ScaledWindProject& operator=(const ScaledWindProject&) = delete;

    // The build context that compiles a material against the staged shaders and this root.
    MaterialBuildContext BuildContext() const
    {
        MaterialBuildContext context{};
        context.AdapterShaderDir = ShaderDir;
        context.CacheRoot = Root / "Shaders";
        context.IncludeDirs = {ShaderDir};
        context.ProjectRoots = {Root};
        return context;
    }

    std::filesystem::path ShaderDir = TestPaths::StagedRenderingShadersDir();
    std::filesystem::path Root;
};

// A Mask canopy that the scaled wind modifier sways. A windStrength of 0 resolves its envelope to zero.
MaterialDocument WindCanopyDocument(const char* name, float windStrength)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = MaterialAlphaMode::Mask;
    doc.vertexModifier = "scaled_wind.glsl";
    doc.properties["windStrength"] = std::vector<float>{windStrength, 0.0f, 0.0f, 1.0f};
    return doc;
}

// One frame of a cascade: why it draws, its static layer mode, and what the world's caster change said.
struct CascadeFrame
{
    CascadeCacheDirtyCause Cause = CascadeCacheDirtyCause::Cached;
    std::optional<StaticCasterLayerMode> Mode; // nullopt: a cached skip, or no static layer
    bool VertexDeformation = false;
};

// One app frame in schedule order (the snapshot, extraction, the census), then one cascade as its
// declare site evaluates it, rendered unless cached. A cascade with a static layer id also evaluates
// that layer. With otherCasterMoves, a dynamic caster that is not in the world moves on every frame.
CascadeFrame RunFrameAndEvaluateCascade(ExtractionHarness& h, CascadeShadowCache& cascades, CascadeRenderInputs& in,
                                        uint64_t frame, bool otherCasterMoves = false)
{
    h.rs.BeginWorldDrawFrame();
    h.StepFrame();
    h.rs.BuildWorldBatchKeys();
    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    const CascadeShadowCache::CasterEpochs epochs = cascades.TrackCasterChanges(h.viewId, 0u, in, changes, {});
    in.CasterEpoch = otherCasterMoves ? epochs.Content + frame : epochs.Content;
    in.DeformationEpoch = epochs.Deformation;
    in.StaticCasterEpoch = epochs.Static;
    const CascadeShadowCache::Decision decision =
        cascades.Evaluate(h.viewId, 0u, frame, in, /*enabled=*/true, /*includeCameraInSettle=*/false);
    CascadeFrame result{};
    result.Cause = decision.Cause;
    result.VertexDeformation = changes.VertexDeformation;
    if (decision.Skip)
        return result;
    if (in.StaticLayerId != 0)
    {
        result.Mode = cascades.EvaluateStaticLayer(h.viewId, 0u, frame, in, /*captureAllowed=*/true, {});
        if (result.Mode == StaticCasterLayerMode::Capture)
            cascades.OnStaticLayerCaptured(h.viewId, 0u, in);
    }
    cascades.OnRendered(h.viewId, 0u, in);
    return result;
}
} // namespace

TEST_F(ExtractionFastPathTest, BoundedCanopyFollowsTheTransformAndExcludesAnimationCarriers)
{
    const ScaledWindProject project("ge_bounded_canopy_");
    ASSERT_TRUE(std::filesystem::exists(project.ShaderDir));
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Materials().SetMaterialBuildContext(project.BuildContext());
    const GUID guid = FixedGuid(0x49);
    const MaterialDocument doc = WindCanopyDocument("BoundedCanopy", 0.5f);
    Material* canopy = h.rs.Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(canopy, nullptr);
    ASSERT_TRUE(canopy->GetDeformationEnvelope().Usable());

    MeshRenderer mr = HarnessRenderer(h);
    mr.materialAssetGuid.Set(guid);
    LocalBounds bounds{};
    bounds.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    ECS::Entity tree = h.world->Create();
    tree.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    tree.Set(mr);
    tree.Set(bounds);
    ECS::Entity carrier = h.world->Create();
    carrier.Set(MakeTransformAt(2.0f, 0.0f, 0.0f));
    carrier.Set(mr);
    carrier.Set(bounds);
    carrier.Set(AnimatorRef{});
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    EXPECT_NE(InstanceFlagsOf(h, tree) & Rendering::kInstanceFlagBoundedMotion, 0u);
    EXPECT_EQ(InstanceFlagsOf(h, tree) & Rendering::kInstanceFlagRigidBounds, 0u);
    EXPECT_EQ(InstanceFlagsOf(h, carrier) & Rendering::kInstanceFlagBoundedMotion, 0u);

    const auto rescale = [&](float x, float y, float z)
    {
        *h.world->GetComponentForWrite<Transform>(tree.GetHandle()) = Transform::FromTRS(
            Mathematics::WorldPosition{}, Mathematics::Quaternion{}, Mathematics::Vector3{x, y, z});
        h.StepFrame();
        return InstanceFlagsOf(h, tree) & Rendering::kInstanceFlagBoundedMotion;
    };
    EXPECT_EQ(rescale(0.5f, 0.5f, 0.5f), 0u);
    EXPECT_EQ(rescale(2.0f, 1.0f, 2.0f), 0u);
    EXPECT_NE(rescale(2.0f, 2.0f, 2.0f), 0u);

    // A parameter edit leaves the program intact. A shader edit can leave its old
    // pass variant drawing with the new material's smaller displacement allowance.
    const Mathematics::Vector4 breeze(0.3f, 0.0f, 0.0f, 1.0f);
    canopy->SetVector(HashStringId("windStrength"), breeze.v, 4u);
    h.StepFrame();
    EXPECT_NE(InstanceFlagsOf(h, tree) & Rendering::kInstanceFlagBoundedMotion, 0u);

    std::ofstream modifier(project.Root / "scaled_wind.glsl", std::ios::binary | std::ios::trunc);
    modifier << R"(// @deformationEnvelope 0.05
vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return position + vec3(0.05 * sin(inst.deformationTimeSeconds), 0.0, 0.0);
}
)";
    modifier.close();
    ASSERT_TRUE(modifier.good());
    NotifyShaderSourcesChanged();
    h.rs.Materials().RecompileMaterialPipeline(guid, doc);
    h.rs.Materials().FlushAsyncMaterialCompiles();
    ASSERT_TRUE(canopy->GetGraphicsPipelineId().IsValid());
    ASSERT_FLOAT_EQ(canopy->GetDeformationEnvelope().Meters, 0.05f);
    h.StepFrame();
    EXPECT_EQ(InstanceFlagsOf(h, tree) & Rendering::kInstanceFlagBoundedMotion, 0u);
}

TEST_F(ExtractionFastPathTest, AFailedModifierSwitchKeepsTheLastGoodWindAllowance)
{
    const ScaledWindProject project("ge_failed_canopy_");
    ASSERT_TRUE(std::filesystem::exists(project.ShaderDir));
    std::ofstream modifier(project.Root / "broken_wind.glsl", std::ios::binary | std::ios::trunc);
    modifier << R"(// @deformationEnvelope 0.05
vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return position + missingWind;
}
)";
    modifier.close();
    ASSERT_TRUE(modifier.good());
    NotifyShaderSourcesChanged();

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Materials().SetMaterialBuildContext(project.BuildContext());
    const GUID guid = FixedGuid(0x4a);
    MaterialDocument doc = WindCanopyDocument("LastGoodWind", 0.3f);
    const Material* canopy = h.rs.Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(canopy, nullptr);
    const auto pipeline = canopy->GetGraphicsPipelineId();
    ASSERT_TRUE(pipeline.IsValid());
    ASSERT_FLOAT_EQ(ResolveDeformationMargin(*canopy).Meters, 0.3f);

    doc.vertexModifier = "broken_wind.glsl";
    ASSERT_EQ(h.rs.Materials().RegisterMaterialFromDocument(guid, doc), canopy);
    ASSERT_EQ(canopy->GetGraphicsPipelineId().Value, pipeline.Value);
    EXPECT_FLOAT_EQ(ResolveDeformationMargin(*canopy).Meters, 0.3f);
}

// A Mask canopy keeps its depth class when its wind goes to 0, so the class bytes
// do not move. A write between frames (the inspector) must still make the shadows
// re-render at rest, or the cascades and point lights keep the last swayed pose.
TEST_F(ExtractionFastPathTest, AZeroEnvelopeFlipThatKeepsTheDepthClassInvalidatesTheShadows)
{
    const ScaledWindProject project("ge_zero_envelope_flip_");
    ASSERT_TRUE(std::filesystem::exists(project.ShaderDir))
        << "staged shader tree not found: " << project.ShaderDir.string();

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Materials().SetMaterialBuildContext(project.BuildContext());

    const GUID canopyGuid = FixedGuid(0x46);
    Material* canopy = h.rs.Materials().RegisterMaterialFromDocument(canopyGuid, WindCanopyDocument("WindCanopy", 0.5f));
    ASSERT_NE(canopy, nullptr);
    ASSERT_TRUE(canopy->GetDeformationEnvelope().Declared) << "the modifier's declaration did not reach the material";
    ASSERT_TRUE(MaterialDeformsVertices(*canopy)) << "the wind is on at registration";
    const uint32_t canopyIndex = canopy->GetGpuSceneMaterialIndex();

    ECS::Entity tree = h.world->Create();
    tree.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(canopyGuid);
    tree.Set(mr);
    LocalBounds bounds{};
    bounds.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    tree.Set(bounds);
    h.world->ProcessCommands();

    CascadeShadowCache cascades;
    CascadeRenderInputs in{};
    in.LightVP.Data()[0] = in.LightVP.Data()[5] = 0.1f;
    in.LightVP.Data()[10] = 0.01f;
    in.LightVP.Data()[15] = 1.0f;
    in.WorldId = h.worldId;
    in.Resolution = 2048;
    uint64_t frame = 0;

    // Sway until extraction takes the fast lane and the sway is the cascade's only cause.
    CascadeCacheDirtyCause cause = CascadeCacheDirtyCause::FirstRender;
    for (int i = 0; i < 8 && !(h.Stats().FastFrame != 0 && cause == CascadeCacheDirtyCause::CasterDeformed); ++i)
        cause = RunFrameAndEvaluateCascade(h, cascades, in, ++frame).Cause;
    ASSERT_NE(h.Stats().FastFrame, 0u);
    ASSERT_EQ(cause, CascadeCacheDirtyCause::CasterDeformed) << "the swaying canopy re-renders the cascade as motion";
    EXPECT_NE(InstanceFlagsOf(h, tree) & GameEngine::Rendering::kInstanceFlagShadowDynamic, 0u)
        << "a swaying caster in a static shadow layer goes stale";

    const Mathematics::Vector4 still(0.0f, 0.0f, 0.0f, 1.0f);
    canopy->SetVector(HashStringId("windStrength"), still.v, 4u);
    const uint64_t casterVersion = h.rs.ReadShadowCasterContentVersion(h.worldId);
    cause = RunFrameAndEvaluateCascade(h, cascades, in, ++frame).Cause;

    ASSERT_FALSE(MaterialDeformsVertices(*canopy)) << "the frame's snapshot holds the zero envelope";
    ASSERT_EQ(h.rs.Materials().GetMaterialDepthClass(canopyIndex), MaterialDepthClass::MaterialDependent)
        << "a Mask material keeps its depth class, so the class bytes cannot carry the flip";
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationMaterialDrawnState, 0u)
        << "the flip must move the drawn-state generation";
    EXPECT_GT(h.rs.ReadShadowCasterContentVersion(h.worldId), casterVersion)
        << "the shadow caches keep the last swayed pose";
    EXPECT_EQ(InstanceFlagsOf(h, tree) & Rendering::kInstanceFlagRigidBounds, 0u)
        << "the vertex modifier still owns the position even when the wind is off";
    const ShadowCasterChangeSet flipChanges = h.rs.ReadShadowCasterChanges(h.worldId);
    EXPECT_TRUE(flipChanges.Unbounded || flipChanges.VertexDeformation)
        << "every point light must refresh, since no caster sphere names the canopy";
    EXPECT_EQ(cause, CascadeCacheDirtyCause::CasterContentChanged)
        << "the cascade must re-render at rest on this frame, not wait in the motion budget";

    EXPECT_NE(InstanceFlagsOf(h, tree) & GameEngine::Rendering::kInstanceFlagShadowDynamic, 0u)
        << "a canopy that just came to rest changed: it is dynamic until it is still for its recent frames";

    RunFrameAndEvaluateCascade(h, cascades, in, ++frame);
    EXPECT_NE(h.Stats().FastFrame, 0u) << "the flip costs one full-lane frame";
}

// A registration that stops the wind of an in-use Mask canopy keeps its depth class, but its records read that it
// deforms its vertices. The next frame must prepare them again.
TEST_F(ExtractionFastPathTest, AnInUseCanopyRegisteredWithItsWindOffRefreshesItsRecords)
{
    const ScaledWindProject project("ge_in_use_wind_off_");
    ASSERT_TRUE(std::filesystem::exists(project.ShaderDir))
        << "staged shader tree not found: " << project.ShaderDir.string();

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Materials().SetMaterialBuildContext(project.BuildContext());

    const GUID canopyGuid = FixedGuid(0x4A);
    Material* canopy =
        h.rs.Materials().RegisterMaterialFromDocument(canopyGuid, WindCanopyDocument("InUseCanopy", 0.5f));
    ASSERT_NE(canopy, nullptr);
    ASSERT_TRUE(MaterialDeformsVertices(*canopy)) << "the wind is on at registration";
    h.world->CreateBatchHandle(1, MakeTransformAt(0.0f, 0.0f, 0.0f), RendererWithMaterial(h, canopyGuid));
    ASSERT_TRUE(h.PrimeToFastPath());

    ASSERT_EQ(h.rs.Materials().RegisterMaterialFromDocument(canopyGuid, WindCanopyDocument("InUseCanopy", 0.0f)),
              canopy);
    ASSERT_FALSE(MaterialDeformsVertices(*canopy)) << "the registration takes the zero envelope";
    ASSERT_EQ(h.rs.Materials().GetMaterialDepthClass(canopy->GetGpuSceneMaterialIndex()),
              MaterialDepthClass::MaterialDependent)
        << "the depth class cannot carry the change";
    h.StepFrame();
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationMaterialDrawnState, 0u)
        << "the records keep the shadow-dynamic state of the swaying canopy";
}

// A material whose zero-envelope verdict is set by its first registration has no drawn record either, so the
// registration leaves the next frame on the fast path.
TEST_F(ExtractionFastPathTest, AZeroEnvelopeMaterialNoRecordDrawsRegistersWithoutAPass)
{
    const ScaledWindProject project("ge_zero_envelope_register_");
    ASSERT_TRUE(std::filesystem::exists(project.ShaderDir))
        << "staged shader tree not found: " << project.ShaderDir.string();

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Materials().SetMaterialBuildContext(project.BuildContext());
    h.world->CreateBatchHandle(64, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
    ASSERT_TRUE(h.PrimeToFastPath());

    Material* canopy =
        h.rs.Materials().RegisterMaterialFromDocument(FixedGuid(0x48), WindCanopyDocument("StillCanopy", 0.0f));
    ASSERT_NE(canopy, nullptr);
    ASSERT_TRUE(canopy->GetDeformationEnvelope().Declared) << "the modifier's declaration did not reach the material";
    ASSERT_FALSE(MaterialDeformsVertices(*canopy)) << "the registration sets the zero-envelope verdict";

    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u) << "escalation bits " << h.Stats().EscalationReasonBits;
}

namespace
{
// One canopy under one kept cascade, stepped one app frame at a time. A dynamic caster that is not
// in the world moves on every frame, so the cascade draws and evaluates its static layer each frame.
// Every step checks the rules that hold on all frames, so a failure names the frame where the rule broke.
struct CanopyUnderKeptCascade
{
    ExtractionHarness& Harness;
    CascadeShadowCache& Cascades;
    CascadeRenderInputs& Inputs;
    const ECS::Entity& Tree;
    const Material& Canopy;
    uint32_t CanopyIndex = 0;
    uint64_t Frame = 0;
    // Whether the newest capture drew the canopy into the static layer.
    std::optional<bool> LayerHoldsCanopy;

    bool CanopyIsStaticCaster() const
    {
        const uint32_t index = Harness.world->GetComponent<MeshGPUData>(Tree.GetHandle())->instanceIndex;
        const auto rows = Harness.rs.GetGPUScene()->GetInstances();
        return index < rows.size() && IsStaticShadowCaster(rows[index].flags);
    }

    // -1 when the canopy has no margin row, so a missing row fails a check for 0 or for a reach.
    float Margin() const
    {
        const std::span<const float> margins = Harness.rs.Materials().MaterialDeformationMarginSpan();
        return CanopyIndex < margins.size() ? margins[CanopyIndex] : -1.0f;
    }

    // One frame, with the rules that hold on every frame.
    CascadeFrame Step()
    {
        const CascadeFrame kept = RunFrameAndEvaluateCascade(Harness, Cascades, Inputs, ++Frame, /*otherCasterMoves=*/true);
        if (kept.Mode == StaticCasterLayerMode::Capture)
            LayerHoldsCanopy = CanopyIsStaticCaster();
        const bool deforms = MaterialDeformsVertices(Canopy);
        EXPECT_FALSE(deforms && CanopyIsStaticCaster()) << "frame " << Frame << ": a swaying caster is static";
        EXPECT_FALSE(deforms && kept.Mode == StaticCasterLayerMode::Restore && LayerHoldsCanopy.value_or(false))
            << "frame " << Frame << ": the kept layer restores the canopy's still pose while it sways";
        return kept;
    }
};
} // namespace

// A game turns a canopy's wind on and then off at runtime through the property that scales its
// declared reach. On the next frame its casters move out of the kept static shadow layer. When
// the wind is off, they join that layer again after they are still for their recent frames.
TEST_F(ExtractionFastPathTest, ARuntimeWindSwitchMovesTheCanopyOutOfTheKeptShadowLayerAndBack)
{
    const ScaledWindProject project("ge_runtime_wind_switch_");
    ASSERT_TRUE(std::filesystem::exists(project.ShaderDir))
        << "staged shader tree not found: " << project.ShaderDir.string();

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Materials().SetMaterialBuildContext(project.BuildContext());

    // A Mask canopy keeps its depth class across the switch, so only the verdict carries it.
    const GUID canopyGuid = FixedGuid(0x47);
    Material* canopy =
        h.rs.Materials().RegisterMaterialFromDocument(canopyGuid, WindCanopyDocument("WindSwitchCanopy", 0.0f));
    ASSERT_NE(canopy, nullptr);
    ASSERT_TRUE(canopy->GetDeformationEnvelope().Declared) << "the modifier's declaration did not reach the material";
    ASSERT_FALSE(MaterialDeformsVertices(*canopy)) << "the wind is off at registration";
    const uint32_t canopyIndex = canopy->GetGpuSceneMaterialIndex();

    ECS::Entity tree = h.world->Create();
    tree.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(canopyGuid);
    tree.Set(mr);
    h.world->ProcessCommands();

    CascadeShadowCache cascades;
    CascadeRenderInputs in{};
    in.LightVP.Data()[0] = in.LightVP.Data()[5] = 0.1f;
    in.LightVP.Data()[10] = 0.01f;
    in.LightVP.Data()[15] = 1.0f;
    in.WorldId = h.worldId;
    in.Resolution = 2048;
    in.StaticLayerId = 0x5157u;
    CanopyUnderKeptCascade run{h, cascades, in, tree, *canopy, canopyIndex};
    constexpr uint32_t kJoinFrames =
        RecentlyChangedCasters::kRecentlyChangedFrames + RecentlyChangedCasters::kJoinIntervalFrames;
    constexpr uint32_t kCaptureFrames = RecentlyChangedCasters::kRecentlyChangedFrames;

    // Still: the new canopy joins the static class, and a capture holds it.
    for (uint32_t i = 0; i <= kJoinFrames && !(run.CanopyIsStaticCaster() && h.Stats().FastFrame != 0); ++i)
        run.Step();
    ASSERT_TRUE(run.CanopyIsStaticCaster()) << "a still canopy joins the static class";
    for (uint32_t i = 0; i < kCaptureFrames && !run.LayerHoldsCanopy.value_or(false); ++i)
        run.Step();
    ASSERT_TRUE(run.LayerHoldsCanopy.value_or(false)) << "the kept layer holds the still canopy";
    EXPECT_EQ(run.Margin(), 0.0f) << "a zero reach widens no culling bounds";

    // On: the frame after the write moves every reader of the verdict.
    const Mathematics::Vector4 wind(0.5f, 0.0f, 0.0f, 1.0f);
    canopy->SetVector(HashStringId("windStrength"), wind.v, 4u);
    const CascadeFrame kept = run.Step();
    ASSERT_TRUE(MaterialDeformsVertices(*canopy)) << "the frame's snapshot holds the wind";
    EXPECT_FALSE(run.CanopyIsStaticCaster()) << "the swaying canopy leaves the static class on the frame after the write";
    EXPECT_TRUE(kept.Mode.has_value() && kept.Mode != StaticCasterLayerMode::Restore)
        << "the cascade draws again and does not restore the kept layer that holds the still canopy";
    EXPECT_GT(run.Margin(), 0.0f) << "the culling bounds widen by the new reach";
    EXPECT_TRUE(h.rs.Materials().SupportsDeformationMotionAt(canopyIndex)) << "the canopy draws motion vectors";
    // Longer than a join takes, so a caster that joins while it sways is found.
    for (uint32_t i = 0; i < kJoinFrames && !HasFailure(); ++i)
        EXPECT_TRUE(run.Step().VertexDeformation) << "a swaying canopy posts its sway on every frame";
    EXPECT_EQ(run.LayerHoldsCanopy, std::optional<bool>(false)) << "the kept layer is captured again without the canopy";

    // Off: the frame after the write moves the verdict; the casters stay moving for their recent frames.
    const Mathematics::Vector4 still(0.0f, 0.0f, 0.0f, 1.0f);
    canopy->SetVector(HashStringId("windStrength"), still.v, 4u);
    run.Step();
    ASSERT_FALSE(MaterialDeformsVertices(*canopy)) << "the frame's snapshot holds the zero reach";
    EXPECT_EQ(run.Margin(), 0.0f);
    EXPECT_FALSE(h.rs.Materials().SupportsDeformationMotionAt(canopyIndex));
    EXPECT_FALSE(run.CanopyIsStaticCaster()) << "a canopy that just came to rest is dynamic for its recent frames";
    uint32_t framesToJoin = 0;
    CascadeFrame joinFrame{};
    while (framesToJoin < kJoinFrames && !run.CanopyIsStaticCaster())
    {
        joinFrame = run.Step();
        ++framesToJoin;
        EXPECT_FALSE(joinFrame.VertexDeformation) << "a still canopy posts no sway";
    }
    ASSERT_TRUE(run.CanopyIsStaticCaster())
        << "the still canopy joins the static class within " << kJoinFrames << " frames";
    EXPECT_GE(framesToJoin, RecentlyChangedCasters::kRecentlyChangedFrames);
    EXPECT_NE(joinFrame.Mode, StaticCasterLayerMode::Restore) << "the join frame restores a layer without the canopy";
    uint32_t framesToCapture = 0;
    for (; framesToCapture < kCaptureFrames && !run.LayerHoldsCanopy.value_or(false); ++framesToCapture)
        run.Step();
    EXPECT_TRUE(run.LayerHoldsCanopy.value_or(false)) << "the kept layer takes the still canopy back";
    EXPECT_EQ(run.Step().Mode, StaticCasterLayerMode::Restore) << "and restores it";
    RecordProperty("framesToJoin", static_cast<int>(framesToJoin));
    RecordProperty("framesToCapture", static_cast<int>(framesToCapture));
}

TEST_F(ExtractionFastPathTest, ViewOpenCloseAndMaskEditEscalate)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);

    // Open a second matching view.
    ViewId second = h.rs.Views().AllocateView("FastPathView2", h.cameraId);
    h.rs.Views().SetViewWorldId(second, h.worldId);
    h.rs.Views().SetViewRenderLayerMask(second, GameEngine::Rendering::RenderLayerMask::Default());
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationViewSet,
              0u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 2u)
        << "the rebuilt cache must emit per-view submissions for the new view";
    ASSERT_TRUE(h.PrimeToFastPath());

    // Layer-mask edit invalidates the cached per-view emission set.
    h.rs.Views().SetViewRenderLayerMask(second, GameEngine::Rendering::RenderLayerMask{0x2u});
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationViewSet,
              0u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    ASSERT_TRUE(h.PrimeToFastPath());

    // Close it again.
    h.rs.Views().ReleaseView(second);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationViewSet,
              0u);
    ASSERT_TRUE(h.PrimeToFastPath());
}

// A probe capture's OnDemand view starting and stopping still escalates (its
// own submissions appear and disappear) but changes nothing a persistent view
// draws: the content versions the TAA stationary certification and the shadow
// caches key on stay put. A mask edit on an Always view still advances them.
TEST_F(ExtractionFastPathTest, OnDemandViewChurnLeavesContentVersions)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ViewId capture = h.rs.Views().AllocateView("FastPathCapture", h.cameraId,
                                               Rendering::ViewPurpose::UtilityCapture,
                                               Rendering::ViewParticipation::OnDemand);
    h.rs.Views().SetViewWorldId(capture, h.worldId);
    h.rs.Views().SetViewRenderLayerMask(capture, GameEngine::Rendering::RenderLayerMask::Default());
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint64_t renderVersion = h.rs.RenderContentVersion(h.worldId);
    const uint64_t casterVersion = h.rs.ReadShadowCasterContentVersion(h.worldId);

    h.rs.Views().RequestViewFrame(capture);
    h.rs.Views().BeginFrame();
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_EQ(h.Stats().EscalationReasonBits, RenderExtractionSystem::kEscalationViewSet);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 2u)
        << "the capture view must be fed while its request is live";
    h.rs.Views().BeginFrame();
    h.StepFrame();
    EXPECT_EQ(h.Stats().EscalationReasonBits, RenderExtractionSystem::kEscalationViewSet)
        << "the expiry frame must escalate on E9 alone";
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    EXPECT_EQ(h.rs.RenderContentVersion(h.worldId), renderVersion);
    EXPECT_EQ(h.rs.ReadShadowCasterContentVersion(h.worldId), casterVersion);

    ASSERT_TRUE(h.PrimeToFastPath());
    h.rs.Views().SetViewRenderLayerMask(h.viewId, GameEngine::Rendering::RenderLayerMask{0x2u});
    h.StepFrame();
    EXPECT_GT(h.rs.RenderContentVersion(h.worldId), renderVersion);
    EXPECT_GT(h.rs.ReadShadowCasterContentVersion(h.worldId), casterVersion);
}

// The churn exception never hides a real change: a renderable that moves in
// the frame an OnDemand view activates still advances both versions.
TEST_F(ExtractionFastPathTest, OnDemandActivationWithAMoverStillBumps)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ViewId capture = h.rs.Views().AllocateView("FastPathCapture", h.cameraId,
                                               Rendering::ViewPurpose::UtilityCapture,
                                               Rendering::ViewParticipation::OnDemand);
    h.rs.Views().SetViewWorldId(capture, h.worldId);
    h.rs.Views().SetViewRenderLayerMask(capture, GameEngine::Rendering::RenderLayerMask::Default());
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint64_t renderVersion = h.rs.RenderContentVersion(h.worldId);
    const uint64_t casterVersion = h.rs.ReadShadowCasterContentVersion(h.worldId);

    mover.Set(MakeTransformAt(0.0f, 9.0f, 0.0f));
    h.rs.Views().RequestViewFrame(capture);
    h.rs.Views().BeginFrame();
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationViewSet, 0u);
    EXPECT_GT(h.rs.RenderContentVersion(h.worldId), renderVersion);
    EXPECT_GT(h.rs.ReadShadowCasterContentVersion(h.worldId), casterVersion);
}

// ---------------------------------------------------------------------------
// T6 — cadence gap: swap windows discarded while extraction was not running
// force the full lane exactly once (the shared SwapGenerationGuard, E3).
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, MissedSwapWindowsEscalateOnce)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    // Extraction disabled for 3 windows while a mover keeps moving: the
    // hierarchy emissions land in windows that are swapped out unseen.
    for (int i = 0; i < 3; ++i)
    {
        mover.Set(MakeTransformAt(0.0f, 10.0f + static_cast<float>(i), 0.0f));
        h.world->ProcessCommands();
        h.hierarchy.Update(*h.world, kDt);
        h.world->SwapComponentDirtyFeed();
    }

    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationMissedWindow,
              0u);
    auto* mg = h.world->GetComponent<MeshGPUData>(mover.GetHandle());
    ASSERT_NE(mg, nullptr);
    const auto& inst = h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex];
    EXPECT_FLOAT_EQ(inst.transform.Data()[13], 12.0f)
        << "the recovery full pass must not leave the mover frozen";
    ASSERT_TRUE(h.PrimeToFastPath());
}

// ---------------------------------------------------------------------------
// T7 — overflow: an overflowed window cannot be trusted (Snapshot is
// incomplete) and must force the full lane.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, FeedOverflowEscalates)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    auto& feed = h.world->GetComponentDirtyFeed();
    for (std::size_t i = 0; i <= ECS::ComponentDirtyFeed::kOverflowCap; ++i)
        feed.Append(e.GetHandle());
    ASSERT_TRUE(feed.Overflowed());

    e.Set(MakeTransformAt(0.0f, 42.0f, 0.0f));
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationFeedOverflow,
              0u);
    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_FLOAT_EQ(h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].transform.Data()[13],
                    42.0f);
}

// ---------------------------------------------------------------------------
// T9 — undo byte-restore under motion: restoring an OLDER Version must
// repaint on the fast path (== compare, not <) via the feed emission the
// unified data-only set body produces.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, UndoVersionBackwardRepaintsOnFastPath)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(1.0f, 2.0f, 3.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    const auto* wtOldPtr = h.world->GetComponent<WorldTransform>(e.GetHandle());
    ASSERT_NE(wtOldPtr, nullptr);
    const WorldTransform wtOld = *wtOldPtr; // bytes incl. Version — the undo payload

    // Move (render at the new spot on a fast frame).
    e.Set(MakeTransformAt(1.0f, 20.0f, 3.0f));
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_FLOAT_EQ(h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].transform.Data()[13],
                    20.0f);

    // Undo: byte-restore WorldTransform only (pose AND the older Version) —
    // the editor's undo shape. The data-only set stamps + emits to the feed;
    // Transform is untouched so the hierarchy's change gate leaves the
    // restored bytes in place.
    e.Set(wtOld);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u)
        << "an undo byte-restore is a value write — it must not escalate";
    EXPECT_GT(h.Stats().FeedPatchedCount, 0u);
    EXPECT_FLOAT_EQ(h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].transform.Data()[13],
                    2.0f)
        << "the restored (older) Version must compare unequal and repaint";
}

// ---------------------------------------------------------------------------
// T10 — unsubscribed world (the thumbnail-world shape): a second extraction
// instance against a world with no WorldTransform feed subscription must
// never take the fast path.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, UnsubscribedWorldStaysOnFullLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    auto thumbWorld = std::make_unique<World>(nullptr); // deliberately NOT feed-subscribed
    RenderExtractionSystem thumbExtraction(&h.rs);

    ViewId thumbView = h.rs.Views().AllocateView("ThumbView", h.cameraId);
    h.rs.Views().SetViewWorldId(thumbView, thumbWorld->GetWorldId());
    h.rs.Views().SetViewRenderLayerMask(thumbView, GameEngine::Rendering::RenderLayerMask::Default());

    ECS::Entity e = thumbWorld->Create();
    e.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    e.Set(mr);
    thumbWorld->ProcessCommands();

    TransformHierarchySystem thumbHierarchy;
    for (int i = 0; i < 5; ++i)
    {
        thumbWorld->ProcessCommands();
        thumbHierarchy.Update(*thumbWorld, kDt);
        thumbExtraction.Update(*thumbWorld, kDt);
        EXPECT_EQ(thumbExtraction.GetStats().FastFrame, 0u)
            << "an unsubscribed world must stay full-lane (E1), frame " << i;
        EXPECT_NE(thumbExtraction.GetStats().EscalationReasonBits &
                      RenderExtractionSystem::kEscalationFeedDisabled,
                  0u);
    }
    auto* mg = thumbWorld->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_NE(mg->instanceIndex, 0xFFFFFFFFu) << "thumbnails must still render";
}

// ---------------------------------------------------------------------------
// T11 — always-refresh subset (D5): per-frame-volatile skinning state is
// picked up on FAST frames with no escalation, while submission-visible
// edits on a morph carrier escalate via the E5 probes (morph carriers are
// probed like every other archetype). Also the T15
// composition's fast-frames clause: a "playing" skinned entity + an idle
// morph carrier must sustain the fast path.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, SubsetRefreshesSkinnedStateAndMorphEditsEscalate)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    auto& skStore = SkeletonStore::Instance();
    const uint32 skeletonId = skStore.CreateSkeleton(1);
    ASSERT_NE(skeletonId, 0u);
    if (auto* skel = skStore.Get(skeletonId))
    {
        skel->Parent = {-1};
        skel->InverseBind.resize(16);
        SetIdentityMatrix(skel->InverseBind.data());
        skel->BindPose.resize(16);
        SetIdentityMatrix(skel->BindPose.data());
        skel->RestTranslation = {0.0f, 0.0f, 0.0f};
        skel->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f};
        skel->RestScale = {1.0f, 1.0f, 1.0f};
        skel->SkinJointCount = 1;
        skel->JointNodes = {0};
    }
    const uint32 runtimeId = skStore.CreateRuntime(skeletonId);
    ASSERT_NE(runtimeId, 0u);
    auto* runtime = skStore.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    runtime->CompactSkinMatrices.Write().resize(12, 0.0f); // non-empty => palette offset consumed
    runtime->SetAtlasPaletteOffset(64u);

    // "Playing" skinned entity: palette offset churns per frame (the
    // SkinningUpload shape) — never probed, refreshed by the subset.
    ECS::Entity skinned = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    SkinnedMeshRenderer smr{};
    smr.skeletonId = skeletonId;
    skinned.Set(smr);
    SkeletonRef skelRef{};
    skelRef.skeletonId = skeletonId;
    skelRef.runtimeId = runtimeId;
    skinned.Set(skelRef);
    AnimatorRef anim{};
    anim.ClipIndex = 1; // hasActiveAnimation
    skinned.Set(anim);

    // Morph carrier (idle): takes no grants while idle, so it must not cost
    // fast frames; its edits are probed like any other archetype's.
    ECS::Entity morph = h.SpawnRenderable(2.0f, 0.0f, 0.0f);
    morph.Set(MorphTargetWeights{});
    LocalBounds lb{};
    lb.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    morph.Set(lb);

    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());

    auto* mgSkinned = h.world->GetComponent<MeshGPUData>(skinned.GetHandle());
    ASSERT_NE(mgSkinned, nullptr);
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[mgSkinned->instanceIndex].skinPaletteOffset,
              64u);

    // Idle frames sustain the fast path (the T15-composition soak premise).
    for (int i = 0; i < 4; ++i)
    {
        h.StepFrame();
        EXPECT_EQ(h.Stats().FastFrame, 1u) << "idle animated scene escalated at frame " << i;
    }

    // Per-frame palette churn: subset picks it up on a fast frame.
    runtime->SetAtlasPaletteOffset(128u);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u) << "palette churn must not escalate";
    EXPECT_GT(h.Stats().SubsetRefreshedCount, 0u);
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[mgSkinned->instanceIndex].skinPaletteOffset,
              128u);

    // Animation stop via AnimatorRef edit: not probed, subset recomputes.
    if (auto* a = h.world->GetComponentForWrite<AnimatorRef>(skinned.GetHandle()))
        a->ClipIndex = 0;
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u) << "AnimatorRef edits must not escalate";
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[mgSkinned->instanceIndex].skinPaletteOffset,
              0u)
        << "stopping playback must drop the palette offset to the bind-pose block";

    // Morph bounds edit: submission-adjacent record input on a morph carrier
    // — must escalate via the LocalBounds probe:
    // with a morph exclusion on the probes this write has NO trigger and the
    // replayed submissions go stale indefinitely.
    auto* mgMorph = h.world->GetComponent<MeshGPUData>(morph.GetHandle());
    ASSERT_NE(mgMorph, nullptr);
    const float radiusBefore =
        h.rs.GetGPUScene()->GetInstances()[mgMorph->instanceIndex].boundingRadius;
    if (auto* b = h.world->GetComponentForWrite<LocalBounds>(morph.GetHandle()))
        b->Box.halfExtents.x = 6.0f;
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u)
        << "a morph-carrier LocalBounds edit must escalate like any other archetype's";
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationProbeLocalBounds,
              0u);
    EXPECT_GT(h.rs.GetGPUScene()->GetInstances()[mgMorph->instanceIndex].boundingRadius,
              radiusBefore)
        << "the escalated full pass must fold the fresh bounds into the instance";
    ASSERT_TRUE(h.PrimeToFastPath());
}

// A standing animated body keeps its palette offset, and so its rows, while other runtimes start or stop
// publishing a palette: a body leaves, another enters, and a third takes the GPU route for a frame.
TEST_F(ExtractionFastPathTest, AStandingAnimatedBodyKeepsItsRowsWhenAnotherRuntimeChangesRoute)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    SkinningUploadSystem upload(&h.rs);

    // Three runtimes with different joint counts. The standing body owns the highest runtime id, so in runtime order
    // every other palette comes before its own.
    auto& skStore = SkeletonStore::Instance();
    struct Body
    {
        uint32 SkeletonId = 0;
        uint32 RuntimeId = 0;
    };
    std::vector<Body> bodies;
    for (const uint32 joints : {4u, 8u, 2u})
    {
        const uint32 skeletonId = skStore.CreateSkeleton(joints);
        ASSERT_NE(skeletonId, 0u);
        const uint32 runtimeId = skStore.CreateRuntime(skeletonId);
        ASSERT_NE(runtimeId, 0u);
        bodies.push_back({skeletonId, runtimeId});
    }
    std::sort(bodies.begin(), bodies.end(), [](const Body& a, const Body& b) { return a.RuntimeId < b.RuntimeId; });
    const Body leaving = bodies[0];
    const Body entering = bodies[1];
    const Body standing = bodies[2];

    ECS::Entity leavingBody = h.world->Create();
    leavingBody.Set(SkeletonRef{leaving.SkeletonId, leaving.RuntimeId});
    ECS::Entity enteringBody = h.world->Create();
    enteringBody.Set(SkeletonRef{entering.SkeletonId, 0u});
    const std::vector<ECS::Entity> parts = {SpawnAnimatedPart(h, 0.0f, standing.SkeletonId, standing.RuntimeId),
                                            SpawnAnimatedPart(h, 3.0f, standing.SkeletonId, standing.RuntimeId)};

    uint32 frame = 0;
    const auto producers = [&] { RunPaletteProducers(h, upload, ++frame); };
    bool fast = false;
    for (int i = 0; i < 6 && !fast; ++i)
    {
        h.StepFrame(producers);
        fast = h.Stats().FastFrame != 0;
    }
    ASSERT_TRUE(fast);
    h.StepFrame(producers);

    const auto rowOffset = [&](const ECS::Entity& part)
    {
        const uint32 slot = h.world->GetComponent<MeshGPUData>(part.GetHandle())->instanceIndex;
        return h.rs.GetGPUScene()->GetInstances()[slot].skinPaletteOffset;
    };
    const uint32 offset = rowOffset(parts[0]);
    ASSERT_NE(offset, SkinPaletteAtlas::kIdentityPaletteOffsetBones) << "the standing body is posed from the atlas";
    ASSERT_EQ(rowOffset(parts[1]), offset);

    const auto expectStanding = [&](const char* step)
    {
        EXPECT_EQ(h.Stats().FastFrame, 1u) << step;
        EXPECT_EQ(h.Stats().SubsetRefreshedCount, 0u) << step << ": the standing body's rows were rewritten";
        EXPECT_EQ(rowOffset(parts[0]), offset) << step;
        EXPECT_EQ(rowOffset(parts[1]), offset) << step;
    };

    h.world->GetComponentForWrite<SkeletonRef>(leavingBody.GetHandle())->runtimeId = 0u;
    h.world->GetComponentForWrite<SkeletonRef>(enteringBody.GetHandle())->runtimeId = entering.RuntimeId;
    h.StepFrame(producers);
    expectStanding("a body leaves and another enters");
    h.StepFrame(producers);
    expectStanding("the frame after");

    const uint32 gpuPosed[] = {entering.RuntimeId};
    h.StepFrame([&] { RunPaletteProducers(h, upload, ++frame, gpuPosed); });
    expectStanding("a runtime takes the GPU route");
    h.StepFrame(producers);
    expectStanding("the runtime comes back to the CPU route");
}

// A skinned mesh that a step turns on after the palette upload has no palette in that frame, and another character can
// own the range that it had. It is not drawn in that frame, and the next one draws it from its own range. A mesh of a
// character that did publish is drawn at once.
TEST_F(ExtractionFastPathTest, ASkinnedMeshTurnedOnAfterThePaletteUploadWaitsForItsPalette)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    SkinningUploadSystem upload(&h.rs);

    auto& skStore = SkeletonStore::Instance();
    const uint32 skeletonId = skStore.CreateSkeleton(4);
    const uint32 returningRuntime = skStore.CreateRuntime(skeletonId);
    const uint32 otherRuntime = skStore.CreateRuntime(skeletonId);
    const EntityHandle returning = SpawnAnimatedPart(h, 0.0f, skeletonId, returningRuntime).GetHandle();
    const EntityHandle other = SpawnAnimatedPart(h, 3.0f, skeletonId, otherRuntime).GetHandle();
    const EntityHandle otherSecondMesh = SpawnAnimatedPart(h, 6.0f, skeletonId, otherRuntime).GetHandle();
    h.world->SetEntityEnabledImmediate(other, false);
    h.world->SetEntityEnabledImmediate(otherSecondMesh, false);

    uint32 frame = 0;
    const auto producers = [&] { RunPaletteProducers(h, upload, ++frame); };
    // The row that draws `mesh`, or null: a mesh that is off keeps its slot, with no mesh in the row.
    const auto drawnRow = [&](EntityHandle mesh) -> const GPUInstance*
    {
        const auto& rows = h.rs.GetGPUScene()->GetInstances();
        const uint32 slot = h.world->GetComponent<MeshGPUData>(mesh)->instanceIndex;
        return slot < rows.size() && rows[slot].meshIndex != 0xFFFFFFFFu ? &rows[slot] : nullptr;
    };

    h.StepFrame(producers);
    ASSERT_NE(drawnRow(returning), nullptr);
    const uint32 firstOffset = drawnRow(returning)->skinPaletteOffset;
    ASSERT_NE(firstOffset, SkinPaletteAtlas::kIdentityPaletteOffsetBones);

    h.world->SetEntityEnabledImmediate(returning, false);
    h.StepFrame(producers);
    ASSERT_EQ(drawnRow(returning), nullptr);
    h.world->SetEntityEnabledImmediate(other, true);
    h.StepFrame(producers);
    ASSERT_NE(drawnRow(other), nullptr);
    ASSERT_EQ(drawnRow(other)->skinPaletteOffset, firstOffset) << "premise: the other character took the free range";

    h.StepFrame([&]
                {
                    producers();
                    h.world->SetEntityEnabledImmediate(returning, true);
                    h.world->SetEntityEnabledImmediate(otherSecondMesh, true);
                });
    EXPECT_EQ(drawnRow(returning), nullptr) << "drawn with the pose of the other character";
    ASSERT_NE(drawnRow(otherSecondMesh), nullptr) << "its runtime published in this frame";
    EXPECT_EQ(drawnRow(otherSecondMesh)->skinPaletteOffset, firstOffset);

    h.StepFrame(producers);
    ASSERT_NE(drawnRow(returning), nullptr) << "the mesh never came back";
    EXPECT_EQ(drawnRow(returning)->skinPaletteOffset, skStore.GetRuntime(returningRuntime)->AtlasPaletteOffsetBones);
    EXPECT_NE(drawnRow(returning)->skinPaletteOffset, firstOffset);
}

// A run of the fast lane reads only the animated members whose row inputs can have changed: the members that moved,
// the member whose SkeletonRef was written, and the member whose clip stopped. It poses the others from what their
// last read kept. The next window settles the moved members.
TEST_F(ExtractionFastPathTest, ASubsetOfNMembersWithMChangedReadsM)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    const uint32 skeletonId = posed.SkeletonId;
    const uint32 runtimeId = posed.RuntimeId;

    constexpr uint32 kMembers = 16;
    std::vector<ECS::Entity> parts;
    for (uint32 i = 0; i < kMembers; ++i)
        parts.push_back(SpawnAnimatedPart(h, 2.0f * static_cast<float>(i), skeletonId, runtimeId));
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().SubsetMemberCount, kMembers);
    EXPECT_EQ(h.Stats().SubsetReadCount, 0u) << "a steady frame reads no member";

    for (uint32 i = 0; i < 3; ++i)
        *h.world->GetComponentForWrite<Transform>(parts[i].GetHandle()) = MakeTransformAt(-5.0f - i, 0.0f, 0.0f);
    // Another runtime of the same skeleton.
    const uint32 otherRuntime = SkeletonStore::Instance().CreateRuntime(skeletonId);
    SkeletonStore::Instance().GetRuntime(otherRuntime)->CompactSkinMatrices.Write().resize(12, 0.0f);
    SkeletonStore::Instance().GetRuntime(otherRuntime)->SetAtlasPaletteOffset(128u);
    h.world->GetComponentForWrite<SkeletonRef>(parts[7].GetHandle())->runtimeId = otherRuntime;
    h.world->GetComponentForWrite<AnimatorRef>(parts[11].GetHandle())->ClipIndex = 0;
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().SubsetReadCount, 5u);
    const uint32 stopped = h.world->GetComponent<MeshGPUData>(parts[11].GetHandle())->instanceIndex;
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[stopped].skinPaletteOffset, 0u)
        << "the stopped clip's row falls back to the bind-pose block";
    const uint32 moved = h.world->GetComponent<MeshGPUData>(parts[7].GetHandle())->instanceIndex;
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[moved].skinPaletteOffset, 128u)
        << "the row follows its new runtime's palette";

    // The feed delivers a move again in the next window: that read settles the moved member (prev := current).
    const auto prevIsCurrent = [&](const ECS::Entity& part)
    {
        const auto& row =
            h.rs.GetGPUScene()->GetInstances()[h.world->GetComponent<MeshGPUData>(part.GetHandle())->instanceIndex];
        return std::memcmp(row.prevTransform.Data(), row.transform.Data(), sizeof(float) * 16) == 0;
    };
    ASSERT_FALSE(prevIsCurrent(parts[0])) << "premise: the moved row carries its motion";
    h.StepFrame();
    for (uint32 i = 0; i < 3; ++i)
        EXPECT_TRUE(prevIsCurrent(parts[i])) << "moved part " << i << " settles in the next window";
    h.StepFrame();
    EXPECT_EQ(h.Stats().SubsetReadCount, 0u) << "a settled member is posed, not read";
}

// The serial subset updates hundreds of poses across chunks. One extra member is read but unchanged.
TEST_F(ExtractionFastPathTest, MovingAnimatedRowsShareOneGrantAndStampOnlyWrittenColumns)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    ECS::Entity idle = SpawnAnimatedPart(h, -1.0f, posed.SkeletonId, posed.RuntimeId);
    idle.Set(LocalBounds{}); // Keep its column separate from every mover.
    constexpr uint32 kMovers = 512;
    std::vector<ECS::Entity> parts;
    for (uint32 i = 0; i < kMovers; ++i)
        parts.push_back(SpawnAnimatedPart(h, static_cast<float>(i), posed.SkeletonId, posed.RuntimeId));
    ASSERT_TRUE(h.PrimeToFastPath());
    Memory::Testing::SettleThreadScratch();

    constexpr uint32 kSteps = 8;
    for (uint32 step = 1; step <= kSteps; ++step)
    {
        h.rs.BeginWorldDrawFrame();
        for (uint32 i = 0; i < kMovers; ++i)
            *h.world->GetComponentForWrite<Transform>(parts[i].GetHandle()) =
                MakeTransformAt(static_cast<float>(i), static_cast<float>(step), 0.0f);
        h.world->EmitComponentDirty(GetComponentTypeId<WorldTransform>(), idle.GetHandle());
        if (step < kSteps)
            h.StepFrame();
    }
    // Each direct transform write has a unique version. The last one in each chunk identifies that chunk.
    FlatSet<uint64> chunks;
    for (const auto& part : parts)
        chunks.Insert(h.world->GetEntityColumnVersion(part.GetHandle(), GetComponentTypeId<Transform>()));
    ASSERT_GT(chunks.Size(), 1u);
    ASSERT_LT(chunks.Size(), kMovers);
    h.world->ProcessCommands();
    h.hierarchy.Update(*h.world, kDt);
    const auto meshType = GetComponentTypeId<MeshGPUData>();
    const uint64 idleStamp = h.world->GetEntityColumnVersion(idle.GetHandle(), meshType);
    const uint64 stamps = h.world->GetColumnStampCount();
    const uint64 version = h.world->GetGlobalSystemVersion();
    uint64 requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        h.extraction->Update(*h.world, kDt);
        requests = scope.Count();
    }
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().SubsetReadCount, kMovers + 1u);
    EXPECT_EQ(h.Stats().SubsetMotionCount, kMovers + 1u) << "only movement marked these parts for a read";
    EXPECT_EQ(h.Stats().SubsetRefreshedCount, kMovers);
    EXPECT_EQ(h.world->GetEntityColumnVersion(idle.GetHandle(), meshType), idleStamp);
    const uint64 movingVersions = h.world->GetGlobalSystemVersion() - version;
    const uint64 stamped = h.world->GetColumnStampCount() - stamps;
    RecordProperty("MovingVersions", static_cast<int>(movingVersions));
    RecordProperty("AnimatedStamps", static_cast<int>(stamped));
    EXPECT_EQ(stamped, chunks.Size());
    const uint64 grant = h.world->GetEntityColumnVersion(parts.front().GetHandle(), meshType);
    EXPECT_GT(grant, version);
    EXPECT_TRUE(std::ranges::all_of(parts, [&](const ECS::Entity& part)
    {
        return h.world->GetEntityColumnVersion(part.GetHandle(), meshType) == grant;
    }));
    const auto& rows = h.rs.GetGPUScene()->GetInstances();
    const uint32 slot = h.world->GetComponent<MeshGPUData>(parts.back().GetHandle())->instanceIndex;
    ASSERT_LT(slot, rows.size());
    EXPECT_FLOAT_EQ(rows[slot].transform.Data()[13], static_cast<float>(kSteps));
    EXPECT_FLOAT_EQ(rows[slot].prevTransform.Data()[13], static_cast<float>(kSteps - 1u));
    EXPECT_EQ(rows[slot].skinPaletteOffset, 64u);
    if (Memory::Testing::kEngineAllocationsCounted)
    {
        RecordProperty("AnimatedRequests", static_cast<int>(requests));
        EXPECT_EQ(requests, 0u);
    }
    h.world->SwapComponentDirtyFeed();
    h.rs.BeginWorldDrawFrame();
    h.StepFrame();
    EXPECT_EQ(h.Stats().SubsetRefreshedCount, kMovers) << "the first stopped frame settles every mover";
    EXPECT_FLOAT_EQ(rows[slot].prevTransform.Data()[13], static_cast<float>(kSteps));

    // Compare to the same extraction at rest so unrelated version increments cancel out.
    h.rs.BeginWorldDrawFrame();
    h.world->ProcessCommands();
    h.hierarchy.Update(*h.world, kDt);
    const uint64 atRest = h.world->GetGlobalSystemVersion();
    h.extraction->Update(*h.world, kDt);
    const uint64 idleVersions = h.world->GetGlobalSystemVersion() - atRest;
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().SubsetRefreshedCount, 0u);
    RecordProperty("IdleVersions", static_cast<int>(idleVersions));
    EXPECT_EQ(movingVersions, idleVersions + 1u);

    // A second writer in the same chunk could mask a missed stamp on the last row.
    h.world->SwapComponentDirtyFeed();
    h.rs.BeginWorldDrawFrame();
    const auto last = parts.back().GetHandle();
    const uint64 beforeMove = h.world->GetGlobalSystemVersion();
    *h.world->GetComponentForWrite<Transform>(last) = MakeTransformAt(static_cast<float>(kMovers - 1u),
                                                                    static_cast<float>(kSteps + 1u), 0.0f);
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    ASSERT_EQ(h.Stats().SubsetRefreshedCount, 1u);
    EXPECT_GT(h.world->GetEntityColumnVersion(last, meshType), beforeMove);
}

TEST_F(ExtractionFastPathTest, ANewPaletteOffsetAloneOverridesTheMotionRead)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime steady = MakePosedRuntime(64u);
    const PosedRuntime shifted = MakePosedRuntime(128u);
    const ECS::Entity parts[] = {SpawnAnimatedPart(h, 0.0f, steady.SkeletonId, steady.RuntimeId),
                                 SpawnAnimatedPart(h, 1.0f, shifted.SkeletonId, shifted.RuntimeId)};
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();
    ASSERT_EQ(h.Stats().SubsetReadCount, 0u);

    for (uint32 step = 1; step <= 2; ++step)
    {
        h.rs.BeginWorldDrawFrame();
        for (uint32 i = 0; i < 2; ++i)
            *h.world->GetComponentForWrite<Transform>(parts[i].GetHandle()) =
                MakeTransformAt(static_cast<float>(i), static_cast<float>(step), 0.0f);
        if (step == 2)
            SkeletonStore::Instance().GetRuntime(shifted.RuntimeId)->SetAtlasPaletteOffset(256u);
        h.StepFrame();

        ASSERT_EQ(h.Stats().FastFrame, 1u);
        EXPECT_EQ(h.Stats().SubsetReadCount, 2u);
        EXPECT_EQ(h.Stats().SubsetMotionCount, step == 1 ? 2u : 0u);
        EXPECT_EQ(h.Stats().SubsetRefreshedCount, 2u);
        const auto& rows = h.rs.GetGPUScene()->GetInstances();
        const uint32 slot = h.world->GetComponent<MeshGPUData>(parts[1].GetHandle())->instanceIndex;
        ASSERT_LT(slot, rows.size());
        EXPECT_EQ(rows[slot].skinPaletteOffset, step == 1 ? 128u : 256u);
        EXPECT_FLOAT_EQ(rows[slot].transform.Data()[13], static_cast<float>(step));
        EXPECT_FLOAT_EQ(rows[slot].prevTransform.Data()[13], static_cast<float>(step - 1));
    }
}

// The feed marks every part. A change to the clip, skeleton or palette must still reach the row in this frame.
TEST_F(ExtractionFastPathTest, AChangeToThePoseOverridesAMoveInTheSameFrame)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime steady = MakePosedRuntime(64u);
    const PosedRuntime shifted = MakePosedRuntime(128u);
    std::vector<ECS::Entity> parts;
    for (uint32 i = 0; i < 5; ++i)
    {
        const PosedRuntime& runtime = i == 2 ? shifted : steady;
        parts.push_back(SpawnAnimatedPart(h, static_cast<float>(i), runtime.SkeletonId, runtime.RuntimeId));
    }
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();
    ASSERT_EQ(h.Stats().SubsetReadCount, 0u);

    for (uint32 i = 0; i < parts.size(); ++i)
        *h.world->GetComponentForWrite<Transform>(parts[i].GetHandle()) =
            MakeTransformAt(static_cast<float>(i), 3.0f, 0.0f);
    h.world->GetComponentForWrite<AnimatorRef>(parts[1].GetHandle())->ClipIndex = 0;
    SkeletonStore::Instance().GetRuntime(shifted.RuntimeId)->SetAtlasPaletteOffset(256u);
    h.world->GetComponentForWrite<SkinnedMeshRenderer>(parts[3].GetHandle())->skeletonId = 0u;
    h.StepFrame();

    ASSERT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().SubsetReadCount, 5u);
    EXPECT_EQ(h.Stats().SubsetMotionCount, 0u) << "a mixed batch reads all inputs together";
    EXPECT_EQ(h.Stats().SubsetRefreshedCount, 5u);
    constexpr uint32 expected[] = {64u, 0u, 256u, 0u, 64u};
    const auto& rows = h.rs.GetGPUScene()->GetInstances();
    for (uint32 i = 0; i < parts.size(); ++i)
    {
        const uint32 slot = h.world->GetComponent<MeshGPUData>(parts[i].GetHandle())->instanceIndex;
        ASSERT_LT(slot, rows.size());
        EXPECT_EQ(rows[slot].skinPaletteOffset, expected[i]);
        EXPECT_FLOAT_EQ(rows[slot].transform.Data()[13], 3.0f);
        EXPECT_FLOAT_EQ(rows[slot].prevTransform.Data()[13], 0.0f);
    }
}

// A member whose SkinnedMeshRenderer drops its skeleton on a fast frame is read in that frame: its row goes back to
// the bind-pose block, though its runtime's palette did not move.
TEST_F(ExtractionFastPathTest, ASkinnedRendererThatDropsItsSkeletonIsReadInThatFrame)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    const ECS::Entity part = SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId);
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    ASSERT_EQ(h.Stats().SubsetReadCount, 0u) << "premise: a warm, unchanged frame reads no member";
    const uint32 slot = h.world->GetComponent<MeshGPUData>(part.GetHandle())->instanceIndex;
    ASSERT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].skinPaletteOffset, 64u);

    h.world->GetComponentForWrite<SkinnedMeshRenderer>(part.GetHandle())->skeletonId = 0u;
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().SubsetReadCount, 1u);
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].skinPaletteOffset, 0u)
        << "a renderer with no skeleton draws the bind-pose block";
}

// A member that the run poses without a read is read when its runtime's palette moved, and its row takes the new
// offset in that frame.
TEST_F(ExtractionFastPathTest, SubsetPoseVisitReadsARowWhosePaletteOffsetMoved)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    const uint32 skeletonId = posed.SkeletonId;
    const uint32 runtimeId = posed.RuntimeId;
    const ECS::Entity part = SpawnAnimatedPart(h, 0.0f, skeletonId, runtimeId);
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();
    ASSERT_EQ(h.Stats().SubsetReadCount, 0u);

    SkeletonStore::Instance().GetRuntime(runtimeId)->SetAtlasPaletteOffset(300u);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().SubsetReadCount, 1u);
    EXPECT_EQ(h.Stats().SubsetRefreshedCount, 1u);
    const uint32 slot = h.world->GetComponent<MeshGPUData>(part.GetHandle())->instanceIndex;
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].skinPaletteOffset, 300u);
}

// A member that the delta lane writes is read at the next run, so the runs that pose it after that use its new mesh.
TEST_F(ExtractionFastPathTest, AMemberTheDeltaLaneWritesIsPosedWithItsNewMesh)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    const ECS::Entity part = SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId);
    Mesh mesh{};
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = 2.0f;
    v1.Position[0] = -2.0f;
    v2.Position[0] = 2.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    const MeshGPUHandle second = h.rs.GetMeshGPURegistry().RegisterSubmesh(MeshGPUKey{FixedGuid(0x34), 0}, mesh);
    ASSERT_TRUE(second.IsValid());
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);

    h.world->GetComponentForWrite<MeshRenderer>(part.GetHandle())->meshGpuHandleId = static_cast<uint64>(second);
    h.StepFrame();
    ASSERT_EQ(h.Stats().DeltaFrame, 1u) << "premise: the delta lane writes the member";
    h.StepFrame();
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().SubsetReadCount, 0u) << "premise: the member is posed, not read";

    const uint32 slot = h.world->GetComponent<MeshGPUData>(part.GetHandle())->instanceIndex;
    const std::size_t moversBefore = h.rs.GetFrameMovers().size();
    h.StepFrame();
    uint32 posedMovers = 0;
    for (std::size_t i = moversBefore; i < h.rs.GetFrameMovers().size(); ++i)
    {
        const auto& mover = h.rs.GetFrameMovers()[i];
        if (mover.InstanceIndex != slot)
            continue;
        ++posedMovers;
        EXPECT_EQ(static_cast<uint64>(mover.MeshHandle), static_cast<uint64>(second))
            << "the pose names the mesh that the delta lane wrote";
    }
    EXPECT_EQ(posedMovers, 1u);
}

// An animated member destroyed between two full passes is read at the next run, and no run after that poses its row.
TEST_F(ExtractionFastPathTest, ADestroyedAnimatedMemberIsNoLongerPosed)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    const PosedRuntime posed = MakePosedRuntime(64u);
    SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId);
    const ECS::Entity destroyed = SpawnAnimatedPart(h, 2.0f, posed.SkeletonId, posed.RuntimeId);
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    const uint32 slot = h.world->GetComponent<MeshGPUData>(destroyed.GetHandle())->instanceIndex;

    const std::size_t moversBefore = h.rs.GetFrameMovers().size();
    h.world->DestroyEntityImmediate(destroyed.GetHandle());
    h.StepFrame();
    ASSERT_EQ(h.Stats().DeltaFrame, 1u) << "premise: no full pass rebuilds the subset";
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    for (std::size_t i = moversBefore; i < h.rs.GetFrameMovers().size(); ++i)
        EXPECT_NE(h.rs.GetFrameMovers()[i].InstanceIndex, slot) << "a run posed the destroyed member's row";
    g_ReleaseScene = nullptr;
}

// A warm frame of the palette producers and the extraction of 64 animated parts asks the heap for nothing, on any
// thread: in a steady frame, in a frame where a runtime takes the GPU route, in the frame where it comes back, and in
// a frame where parts move and post their caster reach.
TEST_F(ExtractionFastPathTest, AWarmAnimatedFrameAsksTheHeapForNothingWhenARuntimeChangesRoute)
{
    constexpr uint32 kMovedParts = 8;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    SkinningUploadSystem upload(&h.rs);
    auto& skStore = SkeletonStore::Instance();
    std::vector<uint32> runtimes;
    std::vector<ECS::Entity> parts;
    for (const uint32 joints : {4u, 8u, 2u, 6u})
    {
        const uint32 skeletonId = skStore.CreateSkeleton(joints);
        ASSERT_NE(skeletonId, 0u);
        const uint32 runtimeId = skStore.CreateRuntime(skeletonId);
        ASSERT_NE(runtimeId, 0u);
        runtimes.push_back(runtimeId);
        for (uint32 i = 0; i < 16; ++i)
            parts.push_back(
                SpawnAnimatedPart(h, 2.0f * static_cast<float>(runtimes.size() * 16 + i), skeletonId, runtimeId));
    }

    uint32 frame = 0;
    const uint32 routeChange[] = {runtimes[0]};
    const auto stepFrame = [&](std::span<const uint32> gpuPosed)
    {
        // An app frame starts a builder frame, so the submit buffers reuse their capacity.
        h.rs.GetWorldDrawBuilder().BeginFrame();
        // A direct call, not a StepFrame callback: a std::function whose capture passes the standard library's small
        // buffer asks the heap inside the counted window.
        RunPaletteProducers(h, upload, ++frame, gpuPosed);
        h.StepFrame();
    };
    // Moves the first parts up by one meter a frame.
    const auto moveParts = [&]
    {
        for (uint32 i = 0; i < kMovedParts; ++i)
        {
            Transform moved = *parts[i].Get<Transform>();
            moved.Translate(0.0f, 1.0f, 0.0f);
            parts[i].Set(moved);
        }
    };
    Memory::Testing::SettleThreadScratch();
    // Warm every shape that the counted frames take, in their order: steady, route change, route back, parts moved.
    for (uint32 i = 0; i < 40; ++i)
    {
        if (i % 4u == 3u)
            moveParts();
        stepFrame(i % 4u == 1u ? std::span<const uint32>(routeChange) : std::span<const uint32>{});
    }
    ASSERT_EQ(h.Stats().FastFrame, 1u);

    const auto countFrame = [&](std::span<const uint32> gpuPosed)
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::Process);
        stepFrame(gpuPosed);
        return scope.Count();
    };
    const uint64_t steady = countFrame({});
    const uint64_t routeChanged = countFrame(routeChange);
    const uint64_t routeBack = countFrame({});
    const auto firstPartY = [&]
    {
        const uint32 slot = h.world->GetComponent<MeshGPUData>(parts[0].GetHandle())->instanceIndex;
        return h.rs.GetGPUScene()->GetInstances()[slot].boundingCenter.y;
    };
    const float restY = firstPartY();
    moveParts();
    const uint64_t partsMoved = countFrame({});
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_FLOAT_EQ(firstPartY(), restY + 1.0f) << "premise: the frame writes the moved rows";
    RecordProperty("SteadyFrameRequests", static_cast<int>(steady));
    RecordProperty("RouteChangeFrameRequests", static_cast<int>(routeChanged));
    RecordProperty("RouteBackFrameRequests", static_cast<int>(routeBack));
    RecordProperty("PartsMovedFrameRequests", static_cast<int>(partsMoved));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(steady, 0u);
    EXPECT_EQ(routeChanged, 0u);
    EXPECT_EQ(routeBack, 0u);
    EXPECT_EQ(partsMoved, 0u);
}

// ---------------------------------------------------------------------------
// A material swap between two ALREADY-registered
// materials on a morph carrier moves no E7 digest and fires no E6 event —
// the MeshRenderer probe is the only trigger, and the replayed submission
// must retarget within one frame.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, MorphCarrierMaterialSwapEscalatesAndRetargetsSubmission)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    // Second material registered registry-direct (bypasses MaterialSystem's
    // index assignment): the E7 digest inputs never move, isolating the
    // probe as the sole trigger.
    const GUID materialB = FixedGuid(0x55);
    {
        MaterialDocument doc{};
        doc.materialName = "FastPathMaterialB";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "surfaces/standard_surface.glsl";
        Material* matB = h.rs.Materials().Registry().Register(materialB, doc);
        ASSERT_NE(matB, nullptr);
        Material::TestFactory::SetGraphicsPipelineId(*matB, Rendering::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(*matB, 0u);
    }

    ECS::Entity morph = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    morph.Set(MorphTargetWeights{});
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    ASSERT_EQ(h.extraction->GetSubmissionsForTest()[0].material->GetGuid(), h.materialGuid);

    if (auto* mr = h.world->GetComponentForWrite<MeshRenderer>(morph.GetHandle()))
        mr->materialAssetGuid.Set(materialB);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u)
        << "a submission-visible edit on a morph carrier must escalate";
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationProbeMeshRenderer,
              0u);
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest()[0].material->GetGuid(), materialB)
        << "the rebuilt submission must carry the swapped material";
    ASSERT_TRUE(h.PrimeToFastPath());
}

// ---------------------------------------------------------------------------
// The FIRST zero->nonzero morph weight edit swaps
// meshGpuHandleId source->runtime with no freed row (fresh registration, no
// E6 event) — the MeshRenderer probe must escalate and the replayed
// submission must carry the runtime mesh handle, not keep drawing the
// unmorphed source indefinitely.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, FirstMorphWeightEditSwapsSubmissionMeshHandle)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    const GUID modelGuid = FixedGuid(0x66);
    auto model = std::make_unique<ModelAsset>(modelGuid,
                                              std::filesystem::path("Synthetic://FastPathMorph"));
    {
        Mesh source{};
        source.Name = "FastPathMorphSource";
        Vertex v0{}, v1{}, v2{};
        v0.Position[1] = 1.0f;
        v1.Position[0] = -1.0f;
        v1.Position[1] = -1.0f;
        v2.Position[0] = 1.0f;
        v2.Position[1] = -1.0f;
        v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
        source.Vertices = {v0, v1, v2};
        source.Indices = {0, 1, 2};
        source.MinBounds[0] = -1.0f;
        source.MinBounds[1] = -1.0f;
        source.MaxBounds[0] = 1.0f;
        source.MaxBounds[1] = 1.0f;
        MorphTarget target{};
        target.Name = "raise";
        target.VertexIndices = {0u};
        target.PositionDeltas = {0.0f, 2.0f, 0.0f};
        source.MorphTargets.push_back(std::move(target));
        Vector<Mesh> meshes;
        meshes.push_back(std::move(source));
        model->SetMeshesForTest(std::move(meshes));
    }

    MorphTargetSystem morphSystem(&h.rs);
    morphSystem.SetModelResolverForTest(
        [&](const GUID& guid) { return guid == modelGuid ? model.get() : nullptr; });

    ECS::Entity morph = h.world->Create();
    morph.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    {
        MeshRenderer mr{};
        mr.modelAssetGuid.Set(modelGuid);
        mr.meshId = 0;
        mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
        mr.materialAssetGuid.Set(h.materialGuid);
        morph.Set(mr);
    }
    morph.Set(MorphTargetWeights{});
    morph.Set(LocalBounds{});
    h.world->ProcessCommands();

    // Frame model with the morph system in its production slot (Extraction/2,
    // before extraction at /6).
    const auto stepWithMorph = [&]()
    {
        h.world->ProcessCommands();
        h.hierarchy.Update(*h.world, kDt);
        morphSystem.Update(*h.world, kDt);
        h.extraction->Update(*h.world, kDt);
        h.world->SwapComponentDirtyFeed();
    };

    // Prime: zero weights -> the source mesh renders; idle morph frames take
    // no grants, so the fast path sustains.
    bool primed = false;
    for (int i = 0; i < 6 && !primed; ++i)
    {
        stepWithMorph();
        primed = h.Stats().FastFrame != 0;
    }
    ASSERT_TRUE(primed) << "idle morph scene never reached the fast path";
    const auto* mrRead = h.world->GetComponent<MeshRenderer>(morph.GetHandle());
    ASSERT_NE(mrRead, nullptr);
    const uint64 sourceHandle = mrRead->meshGpuHandleId;
    ASSERT_NE(sourceHandle, 0u);
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    ASSERT_EQ(static_cast<uint64>(h.extraction->GetSubmissionsForTest()[0].meshHandle),
              sourceHandle);

    // First weight edit: runtime mesh registered fresh (no row freed, no E6).
    if (auto* w = h.world->GetComponentForWrite<MorphTargetWeights>(morph.GetHandle()))
        w->weights[0] = 1.0f;
    stepWithMorph();
    EXPECT_EQ(h.Stats().FastFrame, 0u)
        << "the source->runtime handle swap must escalate via the MeshRenderer probe";
    EXPECT_NE(h.Stats().EscalationReasonBits &
                  RenderExtractionSystem::kEscalationProbeMeshRenderer,
              0u);
    mrRead = h.world->GetComponent<MeshRenderer>(morph.GetHandle());
    ASSERT_NE(mrRead, nullptr);
    ASSERT_NE(mrRead->meshGpuHandleId, sourceHandle) << "morph did not swap the handle";
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    EXPECT_EQ(static_cast<uint64>(h.extraction->GetSubmissionsForTest()[0].meshHandle),
              mrRead->meshGpuHandleId)
        << "the replayed submission must draw the morphed runtime mesh, not the source";
}

// ---------------------------------------------------------------------------
// T12 — GPUScene slot churn (the smoke-particle shape) while meshes ride
// cached submissions: foreign slot add/remove must never clobber a mesh slot
// or destabilize the replay.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, ForeignSlotChurnLeavesCachedSubmissionsStable)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    const uint32 meshSlot = mg->instanceIndex;
    GPUInstance meshBytes = h.rs.GetGPUScene()->GetInstances()[meshSlot];

    // Churn foreign slots the way the smoke simulation does (per-particle
    // AddInstance/RemoveInstance, no ECS writes): frames must stay fast and
    // the mesh slot must stay byte-stable.
    auto* scene = h.rs.GetGPUScene();
    for (int i = 0; i < 6; ++i)
    {
        GPUInstance particle{};
        particle.meshIndex = 0u;
        particle.materialIndex = 0u;
        particle.boundingRadius = 0.1f;
        const uint32 slot = scene->AddInstance(particle);
        EXPECT_NE(slot, meshSlot) << "foreign churn must never claim the mesh slot";
        h.StepFrame();
        EXPECT_EQ(h.Stats().FastFrame, 1u) << "slot churn is not an escalation trigger";
        scene->RemoveInstance(slot);
        h.StepFrame();
        EXPECT_EQ(h.Stats().FastFrame, 1u);
        EXPECT_EQ(0, std::memcmp(&scene->GetInstances()[meshSlot], &meshBytes,
                                 sizeof(GPUInstance)))
            << "mesh instance bytes destabilized at churn round " << i;
        ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
        EXPECT_EQ(h.extraction->GetSubmissionsForTest()[0].instanceIndex, meshSlot);
    }
}

// ---------------------------------------------------------------------------
// T13 — bulk motion stays on the patch lane: motion alone never escalates,
// whatever the mover count (the feed's own overflow cap is E2's).
// ---------------------------------------------------------------------------
namespace
{
std::vector<ECS::Entity> SpawnRenderableGrid(ExtractionHarness& h, int count)
{
    std::vector<ECS::Entity> entities;
    entities.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
        entities.push_back(h.SpawnRenderable(static_cast<float>(i % 256), 0.0f,
                                             static_cast<float>(i / 256)));
    return entities;
}

void MoveAll(std::vector<ECS::Entity>& entities, float height)
{
    for (size_t i = 0; i < entities.size(); ++i)
        entities[i].Set(MakeTransformAt(static_cast<float>(i % 256), height,
                                        static_cast<float>(i / 256)));
}
} // namespace

TEST_F(ExtractionFastPathTest, BulkMotionStaysOnThePatchLane)
{
    // 30,000 movers a frame is ~60,000 feed entries (both windows), well past
    // the patch budget the lane used to escalate at, and under the feed's cap.
    constexpr int kMovers = 30000;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    std::vector<ECS::Entity> entities = SpawnRenderableGrid(h, kMovers);
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);

    for (int frame = 0; frame < 3; ++frame)
    {
        MoveAll(entities, 2.0f + static_cast<float>(frame));
        h.StepFrame();
        EXPECT_EQ(h.Stats().FastFrame, 1u) << "frame " << frame;
        EXPECT_EQ(h.Stats().EscalationReasonBits, 0u) << "frame " << frame;
        EXPECT_EQ(h.Stats().FeedPatchedCount, static_cast<uint32>(kMovers)) << "frame " << frame;
    }
    const auto& rows = h.rs.GetGPUScene()->GetInstances();
    for (const ECS::Entity& e : entities)
    {
        const auto* meshGpu = h.world->GetComponent<MeshGPUData>(e.GetHandle());
        ASSERT_NE(meshGpu, nullptr);
        EXPECT_EQ(rows[meshGpu->instanceIndex].transform.Data()[13], 4.0f);
    }
}

// ---------------------------------------------------------------------------
// E10: an always-refresh subset past its ceiling pins the parallel full lane —
// heavy-animation scenes keep the tool that fits them (D5/D6).
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, SubsetOverCeilingPinsFullLane)
{
    constexpr int kCeiling = 4096; // kMaxAlwaysRefresh
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    // Animation controllers without a renderable bridge must not count against
    // the ceiling. A rendering component that comes later is a structural change,
    // and the pass that prepares the renderer adds it to the subset.
    for (int i = 0; i < 8; ++i)
    {
        ECS::Entity controller = h.world->Create();
        controller.Set(AnimatorRef{});
        controller.Set(SkeletonRef{});
        controller.Set(SkinnedMeshRenderer{});
        controller.Set(MorphTargetWeights{});
    }
    h.world->ProcessCommands();
    for (int i = 0; i < kCeiling; ++i)
    {
        ECS::Entity e = h.world->Create();
        e.Set(MakeTransformAt(static_cast<float>(i % 64), 0.0f, static_cast<float>(i / 64)));
        MeshRenderer mr{};
        mr.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
        mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
        mr.materialAssetGuid.Set(h.materialGuid);
        e.Set(mr);
        e.Set(AnimatorRef{});
    }
    h.world->ProcessCommands();
    // Exactly AT the ceiling stays fast (the compare is deliberately >).
    ASSERT_TRUE(h.PrimeToFastPath(8)) << "a subset exactly at the ceiling must not pin the full lane";

    // One more carrier crosses it: pinned thereafter.
    ECS::Entity extra = h.SpawnRenderable(-1.0f, 0.0f, 0.0f);
    extra.Set(AnimatorRef{});
    h.world->ProcessCommands();
    for (int i = 0; i < 4; ++i)
    {
        h.StepFrame();
        EXPECT_EQ(h.Stats().FastFrame, 0u) << "frame " << i;
    }
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationSubsetOverBudget, 0u);
}

// ---------------------------------------------------------------------------
// T13b — the patch lane on a job system (I6). It forks its build and its row
// writes on the world's pool; with thousands of movers every output must equal
// the same lane run inline (no pool): rows, the frame-mover list in order and
// the caster-change signal. Its rows and movers must also equal the full lane's.
// ---------------------------------------------------------------------------
namespace
{
struct CasterChangeCopy
{
    uint64_t Version = 0;
    bool Unbounded = true;
    std::vector<ShadowCasterChangeSphere> Spheres;
};

// The spheres have padding, so a comparison of their bytes says nothing.
bool SameChange(const ShadowCasterChangeSphere& a, const ShadowCasterChangeSphere& b)
{
    return a.Center.X == b.Center.X && a.Center.Y == b.Center.Y && a.Center.Z == b.Center.Z && a.Radius == b.Radius &&
           a.Class == b.Class && a.Source == b.Source && a.DisplacementBound == b.DisplacementBound &&
           a.MayDeform == b.MayDeform;
}

struct PoolParityCapture
{
    std::vector<std::vector<GPUInstance>> instancesPerFrame;
    std::vector<std::vector<uint32>> moverIndicesPerFrame; // in list order
    std::vector<CasterChangeCopy> casterChangesPerFrame;
    uint32 fastFrames = 0;
};

// Who puts the movers into the component dirty feed, and in what order. The
// hierarchy appends them in chunk order when only Transform is written. A
// producer that also writes WorldTransform directly (a physics sync, say)
// appends them in its own order; the hierarchy then finds the pose already
// current and appends nothing.
enum class MoverWriteOrder
{
    Hierarchy,
    DirectForward,
    DirectReverse,
};

void WriteMover(ECS::Entity& entity, const Transform& transform, MoverWriteOrder order)
{
    entity.Set(transform);
    if (order == MoverWriteOrder::Hierarchy)
        return;
    WorldTransform world = *entity.Get<WorldTransform>();
    world.Position = transform.Position;
    world.Basis = transform.Basis;
    ++world.Version;
    entity.Set(world);
}

PoolParityCapture RunPoolParityScenario(Rendering::IDevice* device, bool fastPath,
                                        JobSystem::WorkStealingThreadPool* pool, MoverWriteOrder order)
{
    constexpr int kRenderables = 6000;
    constexpr size_t kMovers = 5000; // several fork-join chunks
    constexpr int kFrames = 9;
    PoolParityCapture cap;
    ExtractionHarness h;
    if (!h.Initialize(device, fastPath, pool))
        return cap;
    std::vector<ECS::Entity> entities = SpawnRenderableGrid(h, kRenderables);
    for (int frame = 0; frame < kFrames; ++frame)
    {
        // Move frames 2-6, then stop: frames 7-8 carry the settle rebuild.
        if (frame >= 2 && frame <= 6)
            for (size_t step = 0; step < kMovers; ++step)
            {
                const size_t m = order == MoverWriteOrder::DirectReverse ? kMovers - 1 - step : step;
                WriteMover(entities[m],
                           MakeTransformAt(static_cast<float>(m % 256), 1.0f + static_cast<float>(frame),
                                           static_cast<float>(m / 256)),
                           order);
            }
        const size_t moversBefore = h.rs.GetFrameMovers().size();
        h.StepFrame();
        cap.instancesPerFrame.push_back(MaskedInstances(h.rs.GetGPUScene()->GetInstances()));
        std::vector<uint32> movers;
        for (size_t i = moversBefore; i < h.rs.GetFrameMovers().size(); ++i)
            movers.push_back(h.rs.GetFrameMovers()[i].InstanceIndex);
        cap.moverIndicesPerFrame.push_back(std::move(movers));
        const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
        cap.casterChangesPerFrame.push_back(
            {changes.Version, changes.Unbounded, {changes.Spheres.begin(), changes.Spheres.end()}});
        if (h.Stats().FastFrame != 0)
            ++cap.fastFrames;
    }
    return cap;
}

std::vector<uint32> Sorted(std::vector<uint32> values)
{
    std::sort(values.begin(), values.end());
    return values;
}
} // namespace

TEST_F(ExtractionFastPathTest, PatchLaneOnAPoolMatchesTheFullLane)
{
    JobSystem::WorkStealingThreadPool pool(4);
    PoolParityCapture full = RunPoolParityScenario(m_Device, false, &pool, MoverWriteOrder::Hierarchy);
    PoolParityCapture inlinePatch = RunPoolParityScenario(m_Device, true, nullptr, MoverWriteOrder::Hierarchy);
    PoolParityCapture poolPatch = RunPoolParityScenario(m_Device, true, &pool, MoverWriteOrder::Hierarchy);
    ASSERT_EQ(full.instancesPerFrame.size(), poolPatch.instancesPerFrame.size());
    ASSERT_EQ(inlinePatch.instancesPerFrame.size(), poolPatch.instancesPerFrame.size());
    ASSERT_FALSE(full.instancesPerFrame.empty());
    EXPECT_EQ(full.fastFrames, 0u);
    EXPECT_GE(poolPatch.fastFrames, 5u) << "the patch lane never carried the motion; parity is vacuous";
    EXPECT_EQ(inlinePatch.fastFrames, poolPatch.fastFrames);
    for (size_t f = 0; f < poolPatch.instancesPerFrame.size(); ++f)
    {
        const auto& rows = poolPatch.instancesPerFrame[f];
        ASSERT_EQ(rows.size(), inlinePatch.instancesPerFrame[f].size()) << "frame " << f;
        ASSERT_EQ(rows.size(), full.instancesPerFrame[f].size()) << "frame " << f;
        EXPECT_EQ(0, std::memcmp(rows.data(), inlinePatch.instancesPerFrame[f].data(),
                                 rows.size() * sizeof(GPUInstance)))
            << "rows diverged from the inline patch lane at frame " << f;
        EXPECT_EQ(0, std::memcmp(rows.data(), full.instancesPerFrame[f].data(),
                                 rows.size() * sizeof(GPUInstance)))
            << "rows diverged from the full lane at frame " << f;
        EXPECT_EQ(poolPatch.moverIndicesPerFrame[f], inlinePatch.moverIndicesPerFrame[f])
            << "frame-mover list (in order) diverged from the inline patch lane at frame " << f;
        EXPECT_EQ(Sorted(poolPatch.moverIndicesPerFrame[f]), Sorted(full.moverIndicesPerFrame[f]))
            << "frame movers diverged from the full lane at frame " << f;
        const CasterChangeCopy& a = poolPatch.casterChangesPerFrame[f];
        const CasterChangeCopy& b = inlinePatch.casterChangesPerFrame[f];
        EXPECT_EQ(a.Version, b.Version) << "caster version diverged at frame " << f;
        EXPECT_EQ(a.Unbounded, b.Unbounded) << "caster attribution diverged at frame " << f;
        ASSERT_EQ(a.Spheres.size(), b.Spheres.size()) << "frame " << f;
        EXPECT_TRUE(std::equal(a.Spheres.begin(), a.Spheres.end(), b.Spheres.begin(), SameChange))
            << "caster spheres diverged at frame " << f;
    }
}

// The patch lane orders the dirty-feed snapshot by entity index, so its outputs
// do not depend on the order the producers appended in: movers fed in reverse
// give the same rows, the same frame-mover list in the same order and the same
// caster-change signal as movers fed forward.
TEST_F(ExtractionFastPathTest, PatchLaneOutputsDoNotDependOnTheFeedOrder)
{
    PoolParityCapture forward =
        RunPoolParityScenario(m_Device, true, nullptr, MoverWriteOrder::DirectForward);
    PoolParityCapture reverse =
        RunPoolParityScenario(m_Device, true, nullptr, MoverWriteOrder::DirectReverse);
    ASSERT_EQ(forward.instancesPerFrame.size(), reverse.instancesPerFrame.size());
    ASSERT_FALSE(forward.instancesPerFrame.empty());
    EXPECT_GE(reverse.fastFrames, 5u) << "the patch lane never carried the motion; the comparison is vacuous";
    EXPECT_EQ(forward.fastFrames, reverse.fastFrames);
    for (size_t f = 0; f < reverse.instancesPerFrame.size(); ++f)
    {
        const auto& rows = reverse.instancesPerFrame[f];
        ASSERT_EQ(rows.size(), forward.instancesPerFrame[f].size()) << "frame " << f;
        EXPECT_EQ(0, std::memcmp(rows.data(), forward.instancesPerFrame[f].data(), rows.size() * sizeof(GPUInstance)))
            << "rows depend on the feed order at frame " << f;
        EXPECT_EQ(reverse.moverIndicesPerFrame[f], forward.moverIndicesPerFrame[f])
            << "the frame-mover list (in order) depends on the feed order at frame " << f;
        const CasterChangeCopy& a = reverse.casterChangesPerFrame[f];
        const CasterChangeCopy& b = forward.casterChangesPerFrame[f];
        EXPECT_EQ(a.Unbounded, b.Unbounded) << "caster attribution depends on the feed order at frame " << f;
        ASSERT_EQ(a.Spheres.size(), b.Spheres.size()) << "frame " << f;
        EXPECT_TRUE(std::equal(a.Spheres.begin(), a.Spheres.end(), b.Spheres.begin(), SameChange))
            << "caster spheres depend on the feed order at frame " << f;
    }
}

// ---------------------------------------------------------------------------
// T13c — caster attribution on the patch lane (I6). Each sphere must enclose
// the caster's previous and current bounds: the attribution reads the rows
// before the batched row write replaces them.
// ---------------------------------------------------------------------------
namespace
{
ShadowCasterChangeSphere EnclosingSphere(const GPUInstance& previous, const GPUInstance& current)
{
    const float dx = current.boundingCenter.x - previous.boundingCenter.x;
    const float dy = current.boundingCenter.y - previous.boundingCenter.y;
    const float dz = current.boundingCenter.z - previous.boundingCenter.z;
    ShadowCasterChangeSphere sphere{};
    sphere.Center.X = 0.5f * (previous.boundingCenter.x + current.boundingCenter.x);
    sphere.Center.Y = 0.5f * (previous.boundingCenter.y + current.boundingCenter.y);
    sphere.Center.Z = 0.5f * (previous.boundingCenter.z + current.boundingCenter.z);
    sphere.Radius = 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz) +
                    std::max(previous.boundingRadius, current.boundingRadius);
    return sphere;
}

std::vector<ShadowCasterChangeSphere> SortedSpheres(std::vector<ShadowCasterChangeSphere> spheres)
{
    std::sort(spheres.begin(), spheres.end(),
              [](const ShadowCasterChangeSphere& a, const ShadowCasterChangeSphere& b)
              {
                  return std::tie(a.Center.X, a.Center.Y, a.Center.Z, a.Radius) <
                         std::tie(b.Center.X, b.Center.Y, b.Center.Z, b.Radius);
              });
    return spheres;
}

// A cascade light view-projection centered on the origin that covers +/- halfExtent in x and y.
Mathematics::Matrix4x4 CascadeFootprint(float halfExtent)
{
    return Mathematics::MakeScale(Mathematics::Vector3{1.0f / halfExtent, 1.0f / halfExtent, 0.01f});
}

// The cache inputs of a 2048-texel cascade of `worldId` with the light view-projection `lightVP` and no cull planes.
CascadeRenderInputs CascadeFitInputs(uint64_t worldId, const Mathematics::Matrix4x4& lightVP)
{
    CascadeRenderInputs in{};
    in.LightVP = lightVP;
    in.WorldId = worldId;
    in.Resolution = 2048;
    return in;
}
} // namespace

// A character that animates in place changes no instance record. The pose
// change still names it, with the reach the frustum test grants a skinned mesh,
// so a cascade its pose cannot reach keeps its layer.
TEST_F(ExtractionFastPathTest, PoseOnlyChangeNamesTheCarrierWithItsAnimatedReach)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    auto& skStore = SkeletonStore::Instance();
    const uint32 skeletonId = skStore.CreateSkeleton(1);
    ASSERT_NE(skeletonId, 0u);
    const uint32 runtimeId = skStore.CreateRuntime(skeletonId);
    auto* runtime = skStore.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    runtime->CompactSkinMatrices.Write().resize(12, 0.0f); // non-empty => palette offset consumed
    runtime->SetAtlasPaletteOffset(64u);           // frame-stable, as in steady play

    // The carrier's material also sways its vertices. The culling widens the
    // bounds radius by the sway before its skinned slack.
    constexpr float kSwayMeters = 0.25f;
    const GUID swayGuid = FixedGuid(0x88);
    Material* sway = nullptr;
    {
        MaterialDocument doc{};
        doc.materialName = "PosedSwayMaterial";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "surfaces/standard_surface.glsl";
        sway = h.rs.Materials().RegisterMaterialFromDocument(swayGuid, doc);
        ASSERT_NE(sway, nullptr);
        Material::TestFactory::SetGraphicsPipelineId(*sway, Rendering::GraphicsPipelineId{1u});
        ShaderVariantKey key{};
        key.materialKeywords = MaterialKeyword::HasVertexMod;
        Material::TestFactory::SetVariantKey(*sway, key);
        DeformationEnvelopeDeclaration envelope{};
        envelope.ModifierFile = "sway.glsl";
        envelope.Declared = true;
        envelope.Meters = kSwayMeters;
        sway->SetDeformationEnvelope(envelope);
    }

    ECS::Entity skinned = h.SpawnRenderable(20.0f, 0.0f, 0.0f);
    MeshRenderer swayRenderer = *h.world->GetComponent<MeshRenderer>(skinned.GetHandle());
    swayRenderer.materialAssetGuid.Set(swayGuid);
    skinned.Set(swayRenderer);
    SkinnedMeshRenderer smr{};
    smr.skeletonId = skeletonId;
    skinned.Set(smr);
    SkeletonRef skelRef{};
    skelRef.skeletonId = skeletonId;
    skelRef.runtimeId = runtimeId;
    skinned.Set(skelRef);
    AnimatorRef anim{};
    anim.ClipIndex = 1; // hasActiveAnimation
    skinned.Set(anim);
    LocalBounds lb{};
    lb.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    skinned.Set(lb);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());

    const auto slot = h.world->GetComponent<MeshGPUData>(skinned.GetHandle())->instanceIndex;
    const GPUInstance carrier = h.rs.GetGPUScene()->GetInstances()[slot];
    ASSERT_EQ(carrier.skinPaletteOffset, 64u);
    const float x = carrier.boundingCenter.x;
    const float r = carrier.boundingRadius;
    ASSERT_GT(x, 3.0f * r);
    // The test refreshes the margins as the culling does; the extraction only reads
    // them. A sway edited after this refresh waits for the next one.
    const std::span<const float> margins = h.rs.Materials().MaterialDeformationMarginSpan();
    ASSERT_LT(carrier.materialIndex, margins.size());
    ASSERT_EQ(margins[carrier.materialIndex], kSwayMeters);
    DeformationEnvelopeDeclaration wider = sway->GetDeformationEnvelope();
    wider.Meters = 2.0f * kSwayMeters;
    sway->SetDeformationEnvelope(wider);

    // Two cascade footprints centred on the origin: the rest bounds miss both;
    // a pose that reaches 1.25 x the rest radius touches the first.
    CascadeShadowCache cache;
    const Mathematics::Matrix4x4 reached = CascadeFootprint(x - 1.25f * r);
    const Mathematics::Matrix4x4 missed = CascadeFootprint(x - 2.0f * r);
    constexpr uint32_t kView = 1;
    constexpr uint32_t kReached = CascadeShadowCache::kDepthSlotBase;
    constexpr uint32_t kMissed = CascadeShadowCache::kDepthSlotBase + 1;
    const auto track = [&](uint32_t slotIndex, const Mathematics::Matrix4x4& vp)
    {
        return cache
            .TrackCasterChanges(kView, slotIndex, CascadeFitInputs(h.worldId, vp), h.rs.ReadShadowCasterChanges(h.worldId),
                                {})
            .Content;
    };
    const uint64_t before = track(kReached, reached);
    ASSERT_EQ(track(kMissed, missed), before);

    h.StepFrame([&] { h.rs.NotifySkinPaletteContentChanged(h.worldId); });
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    EXPECT_FALSE(changes.Unbounded) << "the extraction names the posed carrier";
    ASSERT_EQ(changes.Spheres.size(), 1u);
    EXPECT_DOUBLE_EQ(changes.Spheres[0].Center.X, x);
    EXPECT_GE(changes.Spheres[0].Radius, kCullMarginConservative * (r + kSwayMeters))
        << "the posed sphere must enclose the widest sphere the shadow culling draws the carrier with";
    EXPECT_EQ(h.rs.Materials().MaterialDeformationMarginSpanAsLastCulled()[carrier.materialIndex], kSwayMeters)
        << "the extraction must not refresh the margins: only the culling does";
    EXPECT_GT(track(kReached, reached), before) << "the animated reach touches this cascade";
    EXPECT_EQ(track(kMissed, missed), before) << "the pose cannot reach this cascade";

    // The same pose change in a frame that writes the carrier's row again at its pose: the row
    // keeps every caster input, so the pose alone names the carrier, with the same reach.
    const ShadowCasterChangeSphere posed = changes.Spheres[0];
    const uint64_t reachedBefore = track(kReached, reached);
    WriteMover(skinned, *skinned.Get<Transform>(), MoverWriteOrder::DirectForward);
    h.StepFrame([&] { h.rs.NotifySkinPaletteContentChanged(h.worldId); });
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    ASSERT_EQ(h.Stats().SubsetRefreshedCount, 1u) << "the carrier's row is written again";
    EXPECT_GT(track(kReached, reached), reachedBefore) << "the animated reach touches this cascade";
    EXPECT_EQ(track(kMissed, missed), before) << "the pose cannot reach this cascade";
    const ShadowCasterChangeSet rewritten = h.rs.ReadShadowCasterChanges(h.worldId);
    EXPECT_FALSE(rewritten.Unbounded);
    ASSERT_EQ(rewritten.Spheres.size(), 1u) << "a row written with the same caster inputs names no caster";
    EXPECT_DOUBLE_EQ(rewritten.Spheres[0].Center.X, posed.Center.X);
    EXPECT_FLOAT_EQ(rewritten.Spheres[0].Radius, posed.Radius);
}

// A swaying caster that moves posts a sphere that holds its swaying tips: the
// point shadow tests a light's reach with the same widened radius.
TEST_F(ExtractionFastPathTest, AMovedSwayingCasterPostsItsDeformationMargin)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    constexpr float kSwayMeters = 0.5f;
    const GUID swayGuid = FixedGuid(0x89);
    MaterialDocument doc{};
    doc.materialName = "MovedSwayMaterial";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    Material* sway = h.rs.Materials().RegisterMaterialFromDocument(swayGuid, doc);
    ASSERT_NE(sway, nullptr);
    Material::TestFactory::SetGraphicsPipelineId(*sway, Rendering::GraphicsPipelineId{1u});
    ShaderVariantKey key{};
    key.materialKeywords = MaterialKeyword::HasVertexMod;
    Material::TestFactory::SetVariantKey(*sway, key);
    DeformationEnvelopeDeclaration envelope{};
    envelope.ModifierFile = "sway.glsl";
    envelope.Declared = true;
    envelope.Meters = kSwayMeters;
    sway->SetDeformationEnvelope(envelope);

    ECS::Entity tree = h.SpawnRenderable(20.0f, 0.0f, 0.0f);
    MeshRenderer swayRenderer = *h.world->GetComponent<MeshRenderer>(tree.GetHandle());
    swayRenderer.materialAssetGuid.Set(swayGuid);
    tree.Set(swayRenderer);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());

    const uint32 slot = h.world->GetComponent<MeshGPUData>(tree.GetHandle())->instanceIndex;
    const GPUInstance rest = h.rs.GetGPUScene()->GetInstances()[slot];
    // The test refreshes the margins as the culling does; the extraction only reads them.
    const std::span<const float> margins = h.rs.Materials().MaterialDeformationMarginSpan();
    ASSERT_LT(rest.materialIndex, margins.size());
    ASSERT_EQ(margins[rest.materialIndex], kSwayMeters);
    h.rs.ReadShadowCasterChanges(h.worldId);

    tree.Set(MakeTransformAt(20.0f, 0.0f, 1.0f));
    h.StepFrame();
    ASSERT_NE(h.Stats().FastFrame, 0u);
    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    ASSERT_FALSE(changes.Unbounded);
    ASSERT_EQ(changes.Spheres.size(), 1u);
    EXPECT_GE(changes.Spheres[0].Radius, 0.5f + rest.boundingRadius + kSwayMeters)
        << "the moved sphere must hold the swaying tips, half the move plus the widened radius";
}

namespace
{
// One change of a caster in one frame.
enum class CasterChange : uint8_t
{
    None,
    Pose,
    MoveWithPose,
    Move,
    CastOff,
    Disable,
    Destroy,
};

const char* CasterChangeName(CasterChange change)
{
    switch (change)
    {
    case CasterChange::None: return "no change";
    case CasterChange::Pose: return "a new pose";
    case CasterChange::MoveWithPose: return "a move with a new pose";
    case CasterChange::Move: return "a move with the pose held";
    case CasterChange::CastOff: return "shadow casting off";
    case CasterChange::Disable: return "the entity disabled";
    case CasterChange::Destroy: return "the entity destroyed";
    }
    return "?";
}

// Applies `change` to `caster` and steps one frame. A move goes 2 m along +x from `x`.
void StepCasterChange(ExtractionHarness& h, ECS::Entity& caster, CasterChange change, float x)
{
    const auto notifyPose = [&h] { h.rs.NotifySkinPaletteContentChanged(h.worldId); };
    switch (change)
    {
    case CasterChange::None:
        h.StepFrame();
        return;
    case CasterChange::Pose:
        h.StepFrame(notifyPose);
        return;
    case CasterChange::MoveWithPose:
        caster.Set(MakeTransformAt(x + 2.0f, 0.0f, 0.0f));
        h.StepFrame(notifyPose);
        return;
    case CasterChange::Move:
        caster.Set(MakeTransformAt(x + 2.0f, 0.0f, 0.0f));
        h.StepFrame();
        return;
    case CasterChange::CastOff:
        h.world->GetComponentForWrite<MeshRenderer>(caster.GetHandle())->shadowCasting = ShadowCasting::Off;
        h.StepFrame();
        return;
    case CasterChange::Disable:
        caster.SetEnabled(false);
        h.StepFrame();
        return;
    case CasterChange::Destroy:
        h.world->DestroyEntityImmediate(caster.GetHandle());
        h.StepFrame();
        return;
    }
}

// Three cascades whose footprints stop `stops[i]` meters short of the caster center `x` on -x.
using CascadeStops = std::array<float, 3>;

// For each cascade of `stops`, true when `frame` advances its caster content.
std::array<bool, 3> CascadesRedrawnBy(ExtractionHarness& h, float x, const CascadeStops& stops,
                                      const std::function<void()>& frame)
{
    CascadeShadowCache cache;
    const auto content = [&](uint32_t i)
    {
        return cache
            .TrackCasterChanges(1, CascadeShadowCache::kDepthSlotBase + i,
                                CascadeFitInputs(h.worldId, CascadeFootprint(x - stops[i])),
                                h.rs.ReadShadowCasterChanges(h.worldId), {})
            .Content;
    };
    std::array<uint64_t, 3> before{};
    for (uint32_t i = 0; i < 3; ++i)
        before[i] = content(i);
    frame();
    std::array<bool, 3> redrawn{};
    for (uint32_t i = 0; i < 3; ++i)
        redrawn[i] = content(i) > before[i];
    return redrawn;
}

// A unit box caster at x = 20 with the harness's rigid material. `skinned` gives it a pose with a frame-stable
// palette offset of 64. The release hook frees the slot of a destroyed caster.
ECS::Entity SpawnUnitBoxCaster(ExtractionHarness& h, bool skinned)
{
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    ECS::Entity caster = h.SpawnRenderable(20.0f, 0.0f, 0.0f);
    LocalBounds lb{};
    lb.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    caster.Set(lb);
    if (skinned)
    {
        auto& skStore = SkeletonStore::Instance();
        const uint32 skeletonId = skStore.CreateSkeleton(1);
        const uint32 runtimeId = skStore.CreateRuntime(skeletonId);
        auto* runtime = skStore.GetRuntime(runtimeId);
        runtime->CompactSkinMatrices.Write().resize(12, 0.0f);
        runtime->SetAtlasPaletteOffset(64u);
        SkinnedMeshRenderer smr{};
        smr.skeletonId = skeletonId;
        caster.Set(smr);
        SkeletonRef skelRef{};
        skelRef.skeletonId = skeletonId;
        skelRef.runtimeId = runtimeId;
        caster.Set(skelRef);
        AnimatorRef anim{};
        anim.ClipIndex = 1;
        caster.Set(anim);
    }
    h.world->ProcessCommands();
    return caster;
}

// The GPU scene row of `caster`.
GPUInstance CasterRow(const ExtractionHarness& h, const ECS::Entity& caster)
{
    return h.rs.GetGPUScene()->GetInstances()[h.world->GetComponent<MeshGPUData>(caster.GetHandle())->instanceIndex];
}
} // namespace

// A skinned caster can draw up to its pose slack past its bounds. Each change of it redraws the cascades that this
// reach touches before or after the change: a cascade that stops 1.25 radii short held its shadow. One that stops
// 2 radii short never did and keeps its content.
TEST_F(ExtractionFastPathTest, EachChangeOfASkinnedCasterRedrawsTheCascadesItsPoseSlackReaches)
{
    for (const CasterChange change : {CasterChange::Pose, CasterChange::MoveWithPose, CasterChange::Move,
                                      CasterChange::CastOff, CasterChange::Disable, CasterChange::Destroy})
    {
        SCOPED_TRACE(CasterChangeName(change));
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        ECS::Entity caster = SpawnUnitBoxCaster(h, true);
        ASSERT_TRUE(h.PrimeToFastPath());
        const GPUInstance row = CasterRow(h, caster);
        ASSERT_EQ(row.skinPaletteOffset, 64u);
        const float x = row.boundingCenter.x;
        const float r = row.boundingRadius;
        const std::array<bool, 3> redrawn = CascadesRedrawnBy(
            h, x, {0.75f * r, 1.25f * r, 2.0f * r}, [&] { StepCasterChange(h, caster, change, x); });
        EXPECT_TRUE(redrawn[0]) << "a cascade inside the bounds";
        EXPECT_TRUE(redrawn[1]) << "a cascade inside the pose slack";
        EXPECT_FALSE(redrawn[2]) << "a cascade past the pose slack";
        g_ReleaseScene = nullptr;
    }
}

// A rigid caster has no pose slack: each change redraws only the cascades that its bounds touch, and a frame with
// no change redraws none.
TEST_F(ExtractionFastPathTest, EachChangeOfARigidCasterRedrawsOnlyTheCascadesItsBoundsReach)
{
    for (const CasterChange change : {CasterChange::None, CasterChange::Move, CasterChange::CastOff,
                                      CasterChange::Disable, CasterChange::Destroy})
    {
        SCOPED_TRACE(CasterChangeName(change));
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        ECS::Entity caster = SpawnUnitBoxCaster(h, false);
        ASSERT_TRUE(h.PrimeToFastPath());
        const GPUInstance row = CasterRow(h, caster);
        ASSERT_EQ(row.skinPaletteOffset, 0u);
        const float x = row.boundingCenter.x;
        const float r = row.boundingRadius;
        const std::array<bool, 3> redrawn = CascadesRedrawnBy(
            h, x, {0.75f * r, 1.25f * r, 2.0f * r}, [&] { StepCasterChange(h, caster, change, x); });
        EXPECT_EQ(redrawn[0], change != CasterChange::None) << "a cascade inside the bounds";
        EXPECT_FALSE(redrawn[1]) << "a cascade past the bounds";
        EXPECT_FALSE(redrawn[2]) << "a cascade far past the bounds";
        g_ReleaseScene = nullptr;
    }
}

// A destroyed caster whose material sways its vertices redraws the cascades that its swaying tips reach, at any
// scale. The tips of a rigid caster reach nothing past its bounds.
TEST_F(ExtractionFastPathTest, ADestroyedSwayingCasterRedrawsTheCascadesItsTipsReach)
{
    constexpr float kSwayMeters = 0.8f;
    for (const float scale : {1.0f, 2.0f})
        for (const bool swaying : {false, true})
        {
            SCOPED_TRACE(::testing::Message() << "scale " << scale << (swaying ? ", swaying" : ", rigid"));
            ExtractionHarness h;
            ASSERT_TRUE(h.Initialize(m_Device, true));
            MaterialDocument doc{};
            doc.lightingModel = "StandardPBR";
            doc.surfaceShader = "surfaces/standard_surface.glsl";
            // A rigid material takes the first margin slot, which the harness's own material reads.
            doc.materialName = "DestroyedRigidMaterial";
            ASSERT_NE(h.rs.Materials().RegisterMaterialFromDocument(FixedGuid(0x8B), doc), nullptr);
            const GUID swayGuid = FixedGuid(0x8A);
            doc.materialName = "DestroyedSwayMaterial";
            Material* sway = h.rs.Materials().RegisterMaterialFromDocument(swayGuid, doc);
            ASSERT_NE(sway, nullptr);
            Material::TestFactory::SetGraphicsPipelineId(*sway, Rendering::GraphicsPipelineId{1u});
            ShaderVariantKey key{};
            key.materialKeywords = MaterialKeyword::HasVertexMod;
            Material::TestFactory::SetVariantKey(*sway, key);
            DeformationEnvelopeDeclaration envelope{};
            envelope.ModifierFile = "sway.glsl";
            envelope.Declared = true;
            envelope.Meters = kSwayMeters;
            sway->SetDeformationEnvelope(envelope);

            ECS::Entity caster = SpawnUnitBoxCaster(h, false);
            caster.Set(Transform::FromTRS(Mathematics::WorldPosition{20.0f, 0.0f, 0.0f}, Mathematics::Quaternion{},
                                          Mathematics::Vector3{scale, scale, scale}));
            if (swaying)
            {
                MeshRenderer renderer = *h.world->GetComponent<MeshRenderer>(caster.GetHandle());
                renderer.materialAssetGuid.Set(swayGuid);
                caster.Set(renderer);
            }
            h.world->ProcessCommands();
            ASSERT_TRUE(h.PrimeToFastPath());
            const GPUInstance row = CasterRow(h, caster);
            // The test refreshes the margins as the culling does; the extraction only reads them.
            const std::span<const float> margins = h.rs.Materials().MaterialDeformationMarginSpan();
            ASSERT_LT(row.materialIndex, margins.size());
            ASSERT_EQ(margins[row.materialIndex], swaying ? kSwayMeters : 0.0f);
            const float x = row.boundingCenter.x;
            const float r = row.boundingRadius;
            const float tip = scale * kSwayMeters;
            const std::array<bool, 3> redrawn =
                CascadesRedrawnBy(h, x, {r - 0.5f * tip, r + 0.75f * tip, r + 1.5f * tip},
                                  [&] { StepCasterChange(h, caster, CasterChange::Destroy, x); });
            EXPECT_TRUE(redrawn[0]) << "a cascade inside the bounds";
            EXPECT_EQ(redrawn[1], swaying) << "a cascade that only a swaying tip reaches";
            EXPECT_FALSE(redrawn[2]) << "a cascade past the tips";
            g_ReleaseScene = nullptr;
        }
}

TEST_F(ExtractionFastPathTest, PatchLaneAttributesCastersAgainstTheirPreviousPose)
{
    constexpr int kRenderables = 120;
    constexpr size_t kMovers = 100;
    JobSystem::WorkStealingThreadPool pool(4);
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true, &pool));
    std::vector<ECS::Entity> entities = SpawnRenderableGrid(h, kRenderables);
    ASSERT_TRUE(h.PrimeToFastPath());

    for (int frame = 0; frame < 3; ++frame)
    {
        const std::vector<GPUInstance> before = h.rs.GetGPUScene()->GetInstances();
        for (size_t m = 0; m < kMovers; ++m)
            entities[m].Set(MakeTransformAt(static_cast<float>(m), 2.0f + 3.0f * static_cast<float>(frame),
                                            4.0f * static_cast<float>(frame)));
        h.rs.BeginWorldDrawFrame();
        const size_t moversBefore = h.rs.GetFrameMovers().size();
        h.StepFrame();
        ASSERT_NE(h.Stats().FastFrame, 0u) << "frame " << frame << " left the patch lane";
        const std::vector<GPUInstance>& after = h.rs.GetGPUScene()->GetInstances();

        std::vector<ShadowCasterChangeSphere> expected;
        for (size_t i = moversBefore; i < h.rs.GetFrameMovers().size(); ++i)
        {
            const uint32 index = h.rs.GetFrameMovers()[i].InstanceIndex;
            expected.push_back(EnclosingSphere(before[index], after[index]));
        }
        ASSERT_EQ(expected.size(), kMovers) << "frame " << frame;

        const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
        ASSERT_FALSE(changes.Unbounded)
            << "frame " << frame << " lost attribution";
        const std::vector<ShadowCasterChangeSphere> actual =
            SortedSpheres({changes.Spheres.begin(), changes.Spheres.end()});
        expected = SortedSpheres(std::move(expected));
        ASSERT_EQ(actual.size(), expected.size()) << "frame " << frame;
        for (size_t i = 0; i < actual.size(); ++i)
        {
            EXPECT_DOUBLE_EQ(actual[i].Center.X, expected[i].Center.X) << "frame " << frame << " sphere " << i;
            EXPECT_DOUBLE_EQ(actual[i].Center.Y, expected[i].Center.Y) << "frame " << frame << " sphere " << i;
            EXPECT_DOUBLE_EQ(actual[i].Center.Z, expected[i].Center.Z) << "frame " << frame << " sphere " << i;
            EXPECT_FLOAT_EQ(actual[i].Radius, expected[i].Radius) << "frame " << frame << " sphere " << i;
        }
    }
}

namespace
{
uint32 SlotOfEntity(const ExtractionHarness& h, const ECS::Entity& e)
{
    return h.world->GetComponent<MeshGPUData>(e.GetHandle())->instanceIndex;
}

// A renderer that casts no shadow. Disabling it sends a frame to the full lane and changes no caster.
ECS::Entity SpawnReceiverOnly(ExtractionHarness& h, float x)
{
    MeshRenderer mr = HarnessRenderer(h);
    mr.shadowCasting = ShadowCasting::Off;
    ECS::Entity receiver = h.world->Create();
    receiver.Set(MakeTransformAt(x, 0.0f, 0.0f));
    receiver.Set(mr);
    h.world->ProcessCommands();
    return receiver;
}

// True when every caster in `casters` is drawn with the static class.
bool AllCastersStatic(const ExtractionHarness& h, const std::vector<ECS::Entity>& casters)
{
    const std::vector<GPUInstance>& rows = h.rs.GetGPUScene()->GetInstances();
    return std::all_of(casters.begin(), casters.end(), [&](const ECS::Entity& caster)
                       { return (rows[SlotOfEntity(h, caster)].flags &
                                 GameEngine::Rendering::kInstanceFlagShadowDynamic) == 0u; });
}

// Steps frames until every caster in `casters` is drawn with the static class again. Returns the
// frames stepped, or -1 when one is still dynamic after 4096 frames.
int StepUntilStatic(ExtractionHarness& h, const std::vector<ECS::Entity>& casters)
{
    for (int frame = 0; frame <= 4096; ++frame)
    {
        if (AllCastersStatic(h, casters))
            return frame;
        h.StepFrame();
    }
    return -1;
}

// A new caster is named at its first bounds, with the dynamic class of its recent frames.
ShadowCasterChangeSphere AddedSphere(const GPUInstance& row)
{
    ShadowCasterChangeSphere sphere = EnclosingSphere(row, row);
    sphere.Class = ShadowCasterClass::Dynamic;
    return sphere;
}
} // namespace

// A full-lane frame names each caster it changed: a moved caster by its previous and
// current bounds, a destroyed or disabled one by its last bounds, a new one by its first.
TEST_F(ExtractionFastPathTest, AFullLaneFrameNamesTheCastersItChanged)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    std::vector<ECS::Entity> entities = SpawnRenderableGrid(h, 8);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, entities), 0);
    const std::vector<GPUInstance> before = h.rs.GetGPUScene()->GetInstances();
    const uint32 moved = SlotOfEntity(h, entities[1]);
    const uint32 destroyed = SlotOfEntity(h, entities[2]);
    const uint32 disabled = SlotOfEntity(h, entities[3]);
    // The read ends the priming frames' advance: the next frame starts its own.
    h.rs.ReadShadowCasterContentVersion(h.worldId);

    entities[1].Set(MakeTransformAt(30.0f, 0.0f, 0.0f));
    h.world->DestroyEntityImmediate(entities[2].GetHandle());
    entities[3].SetEnabled(false);
    const ECS::Entity spawned = h.SpawnRenderable(-30.0f, 0.0f, 0.0f);
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 0u);
    ASSERT_EQ(h.Stats().DeltaFrame, 0u) << "a disable sends the frame to the full lane";
    const std::vector<GPUInstance>& after = h.rs.GetGPUScene()->GetInstances();
    const uint32 added = SlotOfEntity(h, spawned);
    ASSERT_LT(added, after.size());
    const std::vector<ShadowCasterChangeSphere> expected = SortedSpheres(
        {EnclosingSphere(before[moved], after[moved]), EnclosingSphere(before[destroyed], before[destroyed]),
         EnclosingSphere(before[disabled], before[disabled]), AddedSphere(after[added])});

    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    ASSERT_FALSE(changes.Unbounded) << "the full lane names the casters it changed";
    const std::vector<ShadowCasterChangeSphere> actual =
        SortedSpheres({changes.Spheres.begin(), changes.Spheres.end()});
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < actual.size(); ++i)
    {
        EXPECT_DOUBLE_EQ(actual[i].Center.X, expected[i].Center.X) << "sphere " << i;
        EXPECT_DOUBLE_EQ(actual[i].Center.Y, expected[i].Center.Y) << "sphere " << i;
        EXPECT_DOUBLE_EQ(actual[i].Center.Z, expected[i].Center.Z) << "sphere " << i;
        EXPECT_FLOAT_EQ(actual[i].Radius, expected[i].Radius) << "sphere " << i;
        EXPECT_EQ(actual[i].Class, expected[i].Class) << "sphere " << i;
    }
    g_ReleaseScene = nullptr;
}

// A full-lane frame that changes no caster posts no caster change.
TEST_F(ExtractionFastPathTest, AFullLaneFrameThatChangesNoCasterPostsNoChange)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    SpawnRenderableGrid(h, 4);
    ECS::Entity receiver = SpawnReceiverOnly(h, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint64_t version = h.rs.ReadShadowCasterContentVersion(h.worldId);

    receiver.SetEnabled(false);
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 0u);
    ASSERT_EQ(h.Stats().DeltaFrame, 0u);
    EXPECT_EQ(h.rs.ReadShadowCasterContentVersion(h.worldId), version)
        << "a frame that changes no caster changes no shadow";
}

namespace
{
// One app frame: it closes the caster changes of the frame before. `poseChanged` posts a skin pose change as the
// animation systems do.
void StepCasterFrame(ExtractionHarness& h, bool poseChanged)
{
    h.rs.BeginWorldDrawFrame();
    if (poseChanged)
        h.rs.NotifySkinPaletteContentChanged(h.worldId);
    h.StepFrame();
}

std::size_t CountCasterOverflowLines(const std::vector<std::string>& lines, std::string_view casterClass)
{
    Logger::Log::Flush();
    const std::string line = "[ShadowCasters] " + std::string(casterClass) + " caster overflow";
    return TestLog::CountLinesContaining(lines, line);
}
} // namespace

// Each part of a crowd that animates is named, at any size below the ceiling of the change store. A cascade that no
// part reaches keeps its map, and a cascade that one part reaches redraws.
TEST_F(ExtractionFastPathTest, APosedCrowdRedrawsOnlyTheCascadeItReaches)
{
    for (const uint32 partCount : {64u, 65u, 1000u})
    {
        SCOPED_TRACE(partCount);
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        const PosedRuntime posed = MakePosedRuntime(64u);
        // One part stands at the origin, the others from x = 100 m on.
        for (uint32 i = 0; i < partCount; ++i)
            SpawnAnimatedPart(h, i == 0 ? 0.0f : 100.0f + static_cast<float>(i), posed.SkeletonId, posed.RuntimeId);
        ASSERT_TRUE(h.PrimeToFastPath());
        StepCasterFrame(h, false);
        const uint32 unboundedBefore = h.Stats().UnboundedCasterFramesInWindow;

        CascadeShadowCache cache;
        const Mathematics::Matrix4x4 reached = CascadeFootprint(10.0f);
        Mathematics::Matrix4x4 missed = reached;
        missed[3][0] = 100.0f; // centered on x = -1000 m
        const auto contentEpoch = [&](uint32_t cascade, const Mathematics::Matrix4x4& lightVP)
        {
            return cache
                .TrackCasterChanges(1, CascadeShadowCache::kDepthSlotBase + cascade,
                                    CascadeFitInputs(h.worldId, lightVP), h.rs.ReadShadowCasterChanges(h.worldId), {})
                .Content;
        };
        uint64_t reachedEpoch = contentEpoch(0, reached);
        const uint64_t missedEpoch = contentEpoch(1, missed);
        for (uint32 frame = 0; frame < 3; ++frame)
        {
            StepCasterFrame(h, true);
            ASSERT_EQ(h.Stats().FastFrame, 1u);
            EXPECT_EQ(h.Stats().PosedCasterCount, partCount);
            EXPECT_EQ(h.Stats().CasterChangeOverflowBits, 0u);
            EXPECT_EQ(h.Stats().UnboundedCasterCauseBits, 0u);
            EXPECT_EQ(h.Stats().UnboundedCasterFramesInWindow, unboundedBefore);
            const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
            EXPECT_FALSE(changes.Unbounded);
            EXPECT_EQ(changes.Spheres.size(), partCount);
            const uint64_t epoch = contentEpoch(0, reached);
            EXPECT_GT(epoch, reachedEpoch) << "the part at the origin moves its shadow";
            reachedEpoch = epoch;
            EXPECT_EQ(contentEpoch(1, missed), missedEpoch) << "no part reaches this cascade";
        }
    }
}

// Each caster that moves is named by its class on the fast lane and on the full lane: static in its first move, dynamic
// in the moves after it.
TEST_F(ExtractionFastPathTest, AMovedCrowdIsNamedByItsClass)
{
    constexpr uint32 kMovers = 65;
    for (const bool fullLane : {false, true})
    {
        SCOPED_TRACE(fullLane ? "full lane" : "fast lane");
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        std::vector<ECS::Entity> movers = SpawnRenderableGrid(h, kMovers);
        ASSERT_TRUE(h.PrimeToFastPath());
        ASSERT_GE(StepUntilStatic(h, movers), 0);
        StepCasterFrame(h, false);
        for (uint32 frame = 0; frame < 3; ++frame)
        {
            SCOPED_TRACE(frame);
            MoveAll(movers, 1.0f + static_cast<float>(frame));
            if (fullLane)
                h.extraction->RequestFullExtractionNextFrame();
            StepCasterFrame(h, false);
            ASSERT_EQ(h.Stats().FastFrame, fullLane ? 0u : 1u);
            ASSERT_EQ(h.Stats().DeltaFrame, 0u);
            const bool firstMove = frame == 0;
            EXPECT_EQ(h.Stats().MovedStaticCasterCount, firstMove ? kMovers : 0u);
            EXPECT_EQ(h.Stats().MovedDynamicCasterCount, firstMove ? 0u : kMovers);
            EXPECT_EQ(h.Stats().CasterChangeOverflowBits, 0u);
            EXPECT_EQ(h.Stats().UnboundedCasterCauseBits, 0u);
            const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
            EXPECT_FALSE(changes.Unbounded);
            const ShadowCasterClass expected = firstMove ? ShadowCasterClass::Static : ShadowCasterClass::Dynamic;
            EXPECT_EQ(std::count_if(changes.Spheres.begin(), changes.Spheres.end(),
                                    [&](const ShadowCasterChangeSphere& sphere) { return sphere.Class == expected; }),
                      static_cast<std::ptrdiff_t>(kMovers));
        }
    }
}

// A posed crowd at the ceiling of the change store is named. With one part more the dynamic casters are unbounded: the
// stats count every part, name the posed list and the cause, and the log gets one line.
TEST_F(ExtractionFastPathTest, APosedCrowdPastTheCeilingIsCountedAndLoggedOnce)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    uint32 spawned = 0;
    std::vector<std::string> lines;
    for (const bool overflows : {false, true})
    {
        SCOPED_TRACE(overflows);
        const uint32 partCount = kMaxCasterChangesPerClass + (overflows ? 1u : 0u);
        for (; spawned < partCount; ++spawned)
            SpawnAnimatedPart(h, static_cast<float>(spawned % 256u), posed.SkeletonId, posed.RuntimeId);
        for (uint32 frame = 0; frame < 4; ++frame)
            StepCasterFrame(h, false);
        const uint32 unboundedBefore = h.Stats().UnboundedCasterFramesInWindow;
        TestLog::ScopedEngineLogCapture capture(&lines);
        for (uint32 frame = 1; frame <= 3; ++frame)
        {
            StepCasterFrame(h, true);
            ASSERT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationSubsetOverBudget, 0u)
                << "premise: so many animated parts take the full lane in each frame";
            EXPECT_EQ(h.Stats().PosedCasterCount, partCount);
            EXPECT_EQ(h.Stats().CasterChangeOverflowBits,
                      overflows ? kCasterOverflowDynamic | kCasterOverflowPosed : 0u);
            EXPECT_EQ(h.Stats().UnboundedCasterCauseBits,
                      overflows ? RenderExtractionSystem::kUnboundedListOverflow : 0u);
            EXPECT_EQ(h.Stats().UnboundedCasterFramesInWindow, unboundedBefore + (overflows ? frame : 0u));
            const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
            EXPECT_EQ(changes.Unbounded, overflows);
            EXPECT_FALSE(changes.StaticUnbounded());
            EXPECT_EQ(changes.Spheres.size(), overflows ? 0u : partCount);
        }
        StepCasterFrame(h, false);
        EXPECT_EQ(h.Stats().PosedCasterCount, 0u) << "no pose changed";
        EXPECT_EQ(h.Stats().CasterChangeOverflowBits, 0u);
        EXPECT_EQ(h.Stats().UnboundedCasterCauseBits, 0u);
        EXPECT_EQ(CountCasterOverflowLines(lines, "dynamic"), overflows ? 1u : 0u);
    }
}

// Past the ceiling the casters that moved are unbounded for their class only, and the counts go on. A crowd passes the
// static ceiling in its first move and the dynamic one in its second.
TEST_F(ExtractionFastPathTest, AMovedCrowdPastTheCeilingIsUnboundedForItsClass)
{
    constexpr uint32 kMovers = kMaxCasterChangesPerClass + 1u;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    std::vector<ECS::Entity> movers = SpawnRenderableGrid(h, static_cast<int>(kMovers));
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, movers), 0);
    StepCasterFrame(h, false);
    for (const bool firstMove : {true, false})
    {
        SCOPED_TRACE(firstMove);
        MoveAll(movers, firstMove ? 1.0f : 2.0f);
        StepCasterFrame(h, false);
        EXPECT_EQ(h.Stats().MovedStaticCasterCount, firstMove ? kMovers : 0u);
        EXPECT_EQ(h.Stats().MovedDynamicCasterCount, firstMove ? 0u : kMovers);
        EXPECT_EQ(h.Stats().CasterChangeOverflowBits, firstMove ? kCasterOverflowStatic : kCasterOverflowDynamic);
        EXPECT_EQ(h.Stats().UnboundedCasterCauseBits, RenderExtractionSystem::kUnboundedListOverflow);
        const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
        EXPECT_TRUE(changes.Unbounded);
        EXPECT_EQ(changes.StaticUnbounded(), firstMove);
    }
}

// A warm frame of a crowd that animates asks the heap for nothing on any thread, also when each part moves too and so
// posts two changes. The larger crowd passes the storage that the lists reserve at setup.
TEST_F(ExtractionFastPathTest, AWarmFrameOfAPosedCrowdAsksTheHeapForNothing)
{
    for (const uint32 partCount : {65u, 1000u})
    {
        SCOPED_TRACE(partCount);
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        const PosedRuntime posed = MakePosedRuntime(64u);
        std::vector<ECS::Entity> parts;
        for (uint32 i = 0; i < partCount; ++i)
            parts.push_back(SpawnAnimatedPart(h, static_cast<float>(i), posed.SkeletonId, posed.RuntimeId));
        ASSERT_TRUE(h.PrimeToFastPath());

        uint32 step = 0;
        const auto countFrame = [&](bool moved)
        {
            // An app frame starts a builder frame, so the submit buffers reuse their capacity.
            h.rs.GetWorldDrawBuilder().BeginFrame();
            if (moved)
                MoveAll(parts, static_cast<float>(++step));
            const Memory::AllocationCountScope scope(Memory::CountWindow::Process);
            StepCasterFrame(h, true);
            return scope.Count();
        };
        for (uint32 i = 0; i < 40; ++i)
            countFrame(i % 2u == 1u);
        for (const bool moved : {false, true})
        {
            SCOPED_TRACE(moved);
            const uint64_t requests = countFrame(moved);
            EXPECT_EQ(h.Stats().FastFrame, 1u);
            EXPECT_EQ(h.Stats().PosedCasterCount, partCount);
            EXPECT_EQ(h.Stats().MovedDynamicCasterCount, moved ? partCount : 0u);
            const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
            EXPECT_FALSE(changes.Unbounded);
            EXPECT_EQ(changes.Spheres.size(), moved ? 2u * partCount : partCount);
            if (Memory::Testing::kEngineAllocationsCounted)
                EXPECT_EQ(requests, 0u);
        }
    }
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
}

namespace
{
// The posed spheres of `changes`, which hold the reach of each row in `carriers` once and nothing else.
void ExpectPosedReachOf(const ShadowCasterChangeSet& changes, const std::vector<GPUInstance>& carriers)
{
    std::vector<ShadowCasterChangeSphere> posed;
    std::copy_if(changes.Spheres.begin(), changes.Spheres.end(), std::back_inserter(posed),
                 [](const ShadowCasterChangeSphere& sphere) { return sphere.Source == ShadowCasterChangeSource::Pose; });
    ASSERT_EQ(posed.size(), carriers.size());
    posed = SortedSpheres(std::move(posed));
    for (size_t i = 0; i < carriers.size(); ++i)
    {
        EXPECT_DOUBLE_EQ(posed[i].Center.X, carriers[i].boundingCenter.x);
        EXPECT_FLOAT_EQ(posed[i].Radius, CasterReachRadius(carriers[i], {}));
        EXPECT_EQ(posed[i].Class, ShadowCasterClass::Dynamic);
    }
}
} // namespace

// A pose change is named on each lane, also when the frame spawns a caster beside the carriers: the carriers' reach
// and the new caster bound the frame. A frame with no pose change names no carrier.
TEST_F(ExtractionFastPathTest, APoseChangeOffTheFastLaneNamesItsCarriers)
{
    for (const bool fullLane : {false, true})
    {
        SCOPED_TRACE(fullLane ? "full lane" : "delta lane");
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        const PosedRuntime posed = MakePosedRuntime(64u);
        const std::vector<ECS::Entity> parts = {SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId),
                                                SpawnAnimatedPart(h, 3.0f, posed.SkeletonId, posed.RuntimeId)};
        ASSERT_TRUE(h.PrimeToFastPath());
        StepCasterFrame(h, false);
        std::vector<GPUInstance> carriers;
        for (const ECS::Entity& part : parts)
            carriers.push_back(h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, part)]);

        for (const bool poseChanged : {true, false})
        {
            SCOPED_TRACE(poseChanged);
            h.SpawnRenderable(poseChanged ? 10.0f : 20.0f, 0.0f, 0.0f);
            if (fullLane)
                h.extraction->RequestFullExtractionNextFrame();
            StepCasterFrame(h, poseChanged);
            ASSERT_EQ(h.Stats().FastFrame, 0u);
            ASSERT_EQ(h.Stats().DeltaFrame, fullLane ? 0u : 1u);
            EXPECT_EQ(h.Stats().PosedCasterCount, poseChanged ? 2u : 0u);
            EXPECT_EQ(h.Stats().UnboundedCasterCauseBits, 0u);
            const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
            EXPECT_FALSE(changes.Unbounded);
            ExpectPosedReachOf(changes, poseChanged ? carriers : std::vector<GPUInstance>{});
        }
    }
}

// A carrier whose new material still loads keeps its row, and the row still draws the pose. Each frame that waits for
// the material names it.
TEST_F(ExtractionFastPathTest, APoseChangeNamesACarrierThatWaitsForItsMaterial)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    const ECS::Entity part = SpawnAnimatedPart(h, 3.0f, posed.SkeletonId, posed.RuntimeId);
    ASSERT_TRUE(h.PrimeToFastPath());
    StepCasterFrame(h, false);

    h.world->GetComponentForWrite<MeshRenderer>(part.GetHandle())->materialAssetGuid.Set(FixedGuid(0x5B));
    for (const bool fullLane : {false, true})
    {
        SCOPED_TRACE(fullLane ? "full lane" : "delta lane");
        if (fullLane)
            h.extraction->RequestFullExtractionNextFrame();
        StepCasterFrame(h, true);
        ASSERT_EQ(h.Stats().DeltaFrame, fullLane ? 0u : 1u);
        ASSERT_EQ(h.Stats().PendingMaterialLoad, 1u);
        const GPUInstance row = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, part)];
        ASSERT_EQ(row.skinPaletteOffset, 64u) << "premise: the row keeps its palette";
        EXPECT_EQ(h.Stats().PosedCasterCount, 1u);
        const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
        EXPECT_FALSE(changes.Unbounded);
        ExpectPosedReachOf(changes, {row});
    }
}

// A carrier makes no record while its world transform waits for the hierarchy, or while its runtime published no palette
// in the frame. Its row still draws the skin pose of its palette range, so each pose change names it.
TEST_F(ExtractionFastPathTest, APoseChangeNamesACarrierThatWaitsForItsPose)
{
    for (const bool transformWaits : {true, false})
    {
        SCOPED_TRACE(transformWaits ? "waits for its world transform" : "waits for its palette");
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        const PosedRuntime posed = MakePosedRuntime(64u);
        const ECS::Entity part = SpawnAnimatedPart(h, 3.0f, posed.SkeletonId, posed.RuntimeId);
        ASSERT_TRUE(h.PrimeToFastPath());
        StepCasterFrame(h, false);

        if (transformWaits)
            *h.world->GetComponentForWrite<WorldTransform>(part.GetHandle()) = WorldTransform{};
        else
            SkeletonStore::Instance().GetRuntime(posed.RuntimeId)->AtlasPaletteWrittenThisFrame = false;
        h.extraction->RequestFullExtractionNextFrame();
        for (uint32 frame = 0; frame < 2; ++frame)
        {
            SCOPED_TRACE(frame);
            StepCasterFrame(h, true);
            ASSERT_EQ(h.Stats().PendingPose, 1u) << "premise: the renderer makes no record";
            EXPECT_EQ(h.Stats().DeltaFrame, frame) << "a wait takes no full pass, reasons "
                                                   << h.Stats().EscalationReasonBits;
            const GPUInstance row = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, part)];
            ASSERT_EQ(row.skinPaletteOffset, 64u) << "premise: the row keeps its palette";
            EXPECT_EQ(h.Stats().PosedCasterCount, 1u);
            const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
            EXPECT_FALSE(changes.Unbounded);
            ExpectPosedReachOf(changes, {row});
        }
    }
}

// A shader edit retires the pipeline of a material for some frames. A part that moves in one of them is read with no
// pipeline, and its row keeps the mesh, the palette and the cast flag. Each pose change names it like its twin that
// stands still, also after the pipeline is back.
TEST_F(ExtractionFastPathTest, APoseChangeNamesACarrierWhosePipelineIsBuiltAgain)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    const std::vector<ECS::Entity> parts = {SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId),
                                            SpawnAnimatedPart(h, 3.0f, posed.SkeletonId, posed.RuntimeId)};
    const GUID otherGuid = FixedGuid(0x5C);
    Material* const other = RegisterMaterialWithoutPipeline(h, otherGuid);
    ASSERT_NE(other, nullptr);
    Material::TestFactory::SetGraphicsPipelineId(*other, Rendering::GraphicsPipelineId{1u});
    ASSERT_TRUE(h.PrimeToFastPath());
    StepCasterFrame(h, false);

    const Rendering::GraphicsPipelineId pipeline = h.material->GetGraphicsPipelineId();
    *h.world->GetComponentForWrite<Transform>(parts[1].GetHandle()) = MakeTransformAt(3.0f, 1.0f, 0.0f);
    for (const bool building : {true, false})
    {
        SCOPED_TRACE(building ? "the pipeline builds" : "the pipeline is back");
        Material::TestFactory::SetGraphicsPipelineId(*h.material,
                                                     building ? Rendering::GraphicsPipelineId{} : pipeline);
        for (const bool deltaFrame : {true, false})
        {
            SCOPED_TRACE(deltaFrame ? "delta frame" : "fast frame");
            if (deltaFrame)
                h.world->CreateBatchHandle(1, MakeTransformAt(400.0f, 0.0f, 0.0f), RendererWithMaterial(h, otherGuid));
            StepCasterFrame(h, true);
            ASSERT_EQ(h.Stats().FastFrame, deltaFrame ? 0u : 1u);
            ASSERT_EQ(h.Stats().DeltaFrame, deltaFrame ? 1u : 0u);
            std::vector<GPUInstance> carriers;
            for (const ECS::Entity& part : parts)
            {
                carriers.push_back(h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, part)]);
                ASSERT_EQ(carriers.back().skinPaletteOffset, 64u) << "premise: the row keeps its palette";
            }
            EXPECT_EQ(h.Stats().PosedCasterCount, 2u);
            const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
            EXPECT_FALSE(changes.Unbounded);
            ExpectPosedReachOf(changes, carriers);
        }
    }
}

namespace
{
enum class LostAsset : uint8_t
{
    Material,
    Mesh,
};

void ClearAsset(ExtractionHarness& h, const ECS::Entity& entity, LostAsset lost)
{
    auto* renderer = h.world->GetComponentForWrite<MeshRenderer>(entity.GetHandle());
    if (lost == LostAsset::Material)
        renderer->materialAssetGuid.Clear();
    else
        renderer->meshGpuHandleId = 0;
}
} // namespace

// A renderer whose material or mesh is cleared has nothing to draw: its row draws and casts nothing, and one redraw
// removes its old shadow. A twin keeps the mesh and the material in use, so a row left behind would draw each new pose.
TEST_F(ExtractionFastPathTest, ARendererThatLosesItsMaterialOrMeshStopsDrawingAndItsShadowGoes)
{
    for (const bool animated : {true, false})
        for (const LostAsset lost : {LostAsset::Material, LostAsset::Mesh})
            for (const bool fullLane : {false, true})
            {
                SCOPED_TRACE(animated ? "animated" : "rigid");
                SCOPED_TRACE(lost == LostAsset::Material ? "material" : "mesh");
                SCOPED_TRACE(fullLane ? "cleared on the full lane" : "cleared on the delta lane");
                ExtractionHarness h;
                ASSERT_TRUE(h.Initialize(m_Device, true));
                const PosedRuntime posed = MakePosedRuntime(64u);
                const ECS::Entity part = animated ? SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId)
                                                  : h.SpawnRenderable(0.0f, 0.0f, 0.0f);
                SpawnAnimatedPart(h, 400.0f, posed.SkeletonId, posed.RuntimeId);
                ASSERT_TRUE(h.PrimeToFastPath());
                StepCasterFrame(h, false);
                CascadeShadowCache cache;
                const auto contentEpoch = [&]
                {
                    return cache
                        .TrackCasterChanges(1, CascadeShadowCache::kDepthSlotBase,
                                            CascadeFitInputs(h.worldId, CascadeFootprint(10.0f)),
                                            h.rs.ReadShadowCasterChanges(h.worldId), {})
                        .Content;
                };
                const uint64_t drawnEpoch = contentEpoch();

                ClearAsset(h, part, lost);
                if (fullLane)
                    h.extraction->RequestFullExtractionNextFrame();
                StepCasterFrame(h, true);
                ASSERT_EQ(h.Stats().DeltaFrame, fullLane ? 0u : 1u);
                const uint64_t clearedEpoch = contentEpoch();
                EXPECT_GT(clearedEpoch, drawnEpoch) << "the cascade still holds the old shadow";

                for (const bool deltaFrame : {false, true})
                {
                    SCOPED_TRACE(deltaFrame ? "delta frame" : "fast frame");
                    if (deltaFrame)
                        h.SpawnRenderable(800.0f, 0.0f, 0.0f);
                    StepCasterFrame(h, true);
                    ASSERT_EQ(h.Stats().FastFrame, deltaFrame ? 0u : 1u);
                    ASSERT_EQ(h.Stats().DeltaFrame, deltaFrame ? 1u : 0u);
                    const GPUInstance row = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, part)];
                    EXPECT_EQ(row.meshIndex, 0xFFFFFFFFu) << "the row still draws";
                    EXPECT_EQ(row.flags & GameEngine::Rendering::kInstanceFlagCastsShadows, 0u);
                    EXPECT_EQ(h.Stats().PosedCasterCount, 1u) << "only the twin draws the pose";
                    EXPECT_FALSE(h.rs.ReadShadowCasterChanges(h.worldId).Unbounded);
                    EXPECT_EQ(contentEpoch(), clearedEpoch) << "nothing casts into the cascade";
                }
            }
}

// A renderer that gets its material back draws in the same row. It was not drawn in the frame before, so it has no
// motion.
TEST_F(ExtractionFastPathTest, ARendererThatGetsItsMaterialBackDrawsWithNoMotion)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const ECS::Entity part = h.SpawnRenderable(3.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const GPUInstance drawn = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, part)];
    const uint32 slot = SlotOfEntity(h, part);
    ClearAsset(h, part, LostAsset::Material);
    h.StepFrame();
    ASSERT_TRUE(h.extraction->GetSubmissionsForTest().empty());

    h.world->GetComponentForWrite<MeshRenderer>(part.GetHandle())->materialAssetGuid.Set(h.materialGuid);
    h.StepFrame();
    ASSERT_EQ(SlotOfEntity(h, part), slot);
    const GPUInstance row = h.rs.GetGPUScene()->GetInstances()[slot];
    EXPECT_EQ(row.meshIndex, drawn.meshIndex);
    EXPECT_NE(row.flags & GameEngine::Rendering::kInstanceFlagCastsShadows, 0u);
    EXPECT_EQ(std::memcmp(row.transform.Data(), drawn.transform.Data(), sizeof(float) * 16), 0);
    EXPECT_EQ(std::memcmp(row.prevTransform.Data(), row.transform.Data(), sizeof(float) * 16), 0);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
}

// A pose change names only the casters of its world that draw a skin palette: not a rigid caster that moves in the same
// frame, not an animated part that casts no shadow, and not a part of another world.
TEST_F(ExtractionFastPathTest, APoseChangeNamesOnlyThePosedCastersOfItsWorld)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    const ECS::Entity caster = SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId);
    const ECS::Entity shadowless = SpawnAnimatedPart(h, 5.0f, posed.SkeletonId, posed.RuntimeId);
    h.world->GetComponentForWrite<MeshRenderer>(shadowless.GetHandle())->shadowCasting = ShadowCasting::Off;
    std::vector<ECS::Entity> movers = {h.SpawnRenderable(0.0f, 0.0f, 0.0f)};
    ASSERT_TRUE(h.PrimeToFastPath());
    StepCasterFrame(h, false);
    GPUInstance otherWorldRow = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, caster)];
    otherWorldRow.flags = (otherWorldRow.flags & 0xFFFFu) | (Rendering::PackWorldKey16(h.worldId + 1u) << 16u);
    ASSERT_NE(h.rs.GetGPUScene()->AddInstance(otherWorldRow), GPUScene::kInvalidInstanceIndex);

    MoveAll(movers, 1.0f);
    StepCasterFrame(h, true);
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    ASSERT_EQ(h.Stats().FeedPatchedCount, 1u) << "premise: the rigid caster moves in the same frame";
    EXPECT_EQ(h.Stats().PosedCasterCount, 1u);
    ExpectPosedReachOf(h.rs.ReadShadowCasterChanges(h.worldId),
                       {h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, caster)]});
}

// With no view, no lane walks the renderers: a pose change stays unnamed, and the cause says so.
TEST_F(ExtractionFastPathTest, APoseChangeInAFrameWithNoViewStaysUnnamed)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_TRUE(h.rs.Views().ReleaseView(h.viewId));
    ASSERT_TRUE(h.rs.Views().GetViews().empty());

    StepCasterFrame(h, true);
    EXPECT_EQ(h.Stats().PosedCasterCount, 0u);
    EXPECT_NE(h.Stats().UnboundedCasterCauseBits & RenderExtractionSystem::kUnboundedPoseUnnamed, 0u);
    EXPECT_TRUE(h.rs.ReadShadowCasterChanges(h.worldId).Unbounded);
}

// A frame that escalates only for OnDemand view churn takes the full lane, which names the pose of its carrier. The
// view set names no caster row, so the frame stays unbounded.
TEST_F(ExtractionFastPathTest, PoseChangeInAViewChurnFrameIsNamedAndTheViewSetStaysUnbounded)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    SpawnAnimatedPart(h, 0.0f, posed.SkeletonId, posed.RuntimeId);
    ViewId capture = h.rs.Views().AllocateView("PoseChurnCapture", h.cameraId,
                                               Rendering::ViewPurpose::UtilityCapture,
                                               Rendering::ViewParticipation::OnDemand);
    h.rs.Views().SetViewWorldId(capture, h.worldId);
    h.rs.Views().SetViewRenderLayerMask(capture, GameEngine::Rendering::RenderLayerMask::Default());
    ASSERT_TRUE(h.PrimeToFastPath());

    h.rs.Views().RequestViewFrame(capture);
    h.rs.BeginWorldDrawFrame();
    h.StepFrame([&] { h.rs.NotifySkinPaletteContentChanged(h.worldId); });
    ASSERT_EQ(h.Stats().EscalationReasonBits, RenderExtractionSystem::kEscalationViewSet);
    EXPECT_EQ(h.Stats().PosedCasterCount, 1u);
    EXPECT_EQ(h.Stats().UnboundedCasterCauseBits, RenderExtractionSystem::kUnboundedViewSet);
    EXPECT_TRUE(h.rs.ReadShadowCasterChanges(h.worldId).Unbounded);
}

// The package producers join the change store after the extraction. Their overflow of the store's own limit shows in
// the next tick, once, with the moved counts at zero. The skin pose change that opens that tick's advance before the
// extraction does not lose it.
TEST_F(ExtractionFastPathTest, AnOverflowOfTheChangeStoreShowsInTheNextTick)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const std::shared_ptr<ShadowCasterChangeStage> stage = h.rs.CreateShadowCasterChangeStage();
    // Ends the unbounded advance of the priming frames, which takes no sphere.
    StepCasterFrame(h, false);

    for (const ShadowCasterClass casterClass : {ShadowCasterClass::Static, ShadowCasterClass::Dynamic})
    {
        ShadowCasterChangeSphere sphere{};
        sphere.Radius = 1.0f;
        sphere.Class = casterClass;
        stage->Post(h.worldId, std::vector<ShadowCasterChangeSphere>(kMaxCasterChangesPerClass + 1u, sphere));
        StepCasterFrame(h, true);
        EXPECT_EQ(h.Stats().CasterChangeOverflowBits,
                  casterClass == ShadowCasterClass::Static ? kCasterOverflowStatic : kCasterOverflowDynamic);
        EXPECT_EQ(h.Stats().UnboundedCasterCauseBits, RenderExtractionSystem::kUnboundedListOverflow);
        EXPECT_EQ(h.Stats().MovedStaticCasterCount + h.Stats().MovedDynamicCasterCount, 0u);
        StepCasterFrame(h, false);
        EXPECT_EQ(h.Stats().CasterChangeOverflowBits, 0u);
        EXPECT_EQ(h.Stats().UnboundedCasterCauseBits, 0u);
    }
}

// Each cause that names no caster has a bit of its own.
TEST_F(ExtractionFastPathTest, EachCauseThatNamesNoCasterHasItsBit)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    MaterialDocument doc = PlainMaterialDocument("CauseMaterial");
    doc.alphaMode = MaterialAlphaMode::Mask;
    ASSERT_NE(RegisterDrawableMaterial(h, FixedGuid(0x5A), doc), nullptr);
    h.world->CreateBatchHandle(1, MakeTransformAt(0.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x5A)));
    h.SpawnRenderable(3.0f, 0.0f, 0.0f);
    // One release more than the GPU scene retains.
    const std::vector<ECS::Entity> released = SpawnRenderableGrid(h, 1025);

    const auto causeOf = [&](const std::function<void()>& change)
    {
        EXPECT_TRUE(h.PrimeToFastPath());
        change();
        StepCasterFrame(h, false);
        EXPECT_EQ(h.Stats().FastFrame, 0u);
        EXPECT_TRUE(h.rs.ReadShadowCasterChanges(h.worldId).StaticUnbounded());
        return h.Stats().UnboundedCasterCauseBits;
    };
    EXPECT_EQ(causeOf([&]
                      {
                          for (const ECS::Entity& entity : released)
                              h.world->DestroyEntityImmediate(entity.GetHandle());
                      }),
              RenderExtractionSystem::kUnboundedReleaseLogLost);
    EXPECT_EQ(causeOf([&]
                      {
                          // More changes than the mesh registry keeps.
                          for (int i = 1; i <= 1100; ++i)
                              h.rs.GetMeshGPURegistry().RegisterSubmesh({FixedGuid(0x11), 0},
                                                                        TriangleMesh(1.0f + 0.01f * i));
                      }),
              RenderExtractionSystem::kUnboundedMeshReload);
    EXPECT_EQ(causeOf([&]
                      {
                          doc.alphaMode = MaterialAlphaMode::Blend;
                          RegisterDrawableMaterial(h, FixedGuid(0x5A), doc);
                      }),
              RenderExtractionSystem::kUnboundedMaterialDrawnState);
    EXPECT_EQ(causeOf([&] { h.rs.Views().SetViewRenderLayerMask(h.viewId, Rendering::RenderLayerMask{0x2u}); }),
              RenderExtractionSystem::kUnboundedViewSet);
    g_ReleaseScene = nullptr;
}

// A producer that writes the pose of a caster again unchanged (a physics sync, say) writes its row
// again, and the row keeps every caster input. Many such rows name no caster, so they do not make
// every shadow draw again.
TEST_F(ExtractionFastPathTest, CastersWrittenAgainAtTheirPoseNameNoCaster)
{
    constexpr int kCasters = 70;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    std::vector<ECS::Entity> casters = SpawnRenderableGrid(h, kCasters);
    ASSERT_TRUE(h.PrimeToFastPath());
    const std::vector<GPUInstance> before = h.rs.GetGPUScene()->GetInstances();
    // The read ends the priming frames' advance: the next frame starts its own.
    h.rs.ReadShadowCasterContentVersion(h.worldId);

    for (ECS::Entity& caster : casters)
        WriteMover(caster, *caster.Get<Transform>(), MoverWriteOrder::DirectForward);
    h.StepFrame();
    ASSERT_NE(h.Stats().FastFrame, 0u);
    ASSERT_EQ(h.Stats().FeedPatchedCount, static_cast<uint32>(kCasters)) << "every caster row is written again";
    const std::vector<GPUInstance>& after = h.rs.GetGPUScene()->GetInstances();
    ASSERT_EQ(after.size(), before.size());
    ASSERT_EQ(0, std::memcmp(after.data(), before.data(), after.size() * sizeof(GPUInstance)))
        << "premise: the rows are written with the same caster inputs";
    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    EXPECT_FALSE(changes.Unbounded) << "no caster changed, so no shadow draws again";
    EXPECT_TRUE(changes.Spheres.empty());
}

namespace
{
// Steps one frame after `edit` and expects one caster sphere: the one around the rows of `caster`
// before and after the frame. `change` names the edit in a failure.
void ExpectOneCasterSphereAfter(ExtractionHarness& h, const ECS::Entity& caster, const char* change,
                                const std::function<void()>& edit)
{
    const GPUInstance before = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, caster)];
    const uint64_t versionBefore = h.rs.ReadShadowCasterContentVersion(h.worldId);
    edit();
    h.StepFrame();
    const GPUInstance after = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, caster)];
    const ShadowCasterChangeSphere expected = EnclosingSphere(before, after);
    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    ASSERT_NE(changes.Version, versionBefore) << change << ": the frame posts no caster change";
    EXPECT_FALSE(changes.Unbounded) << change;
    ASSERT_EQ(changes.Spheres.size(), 1u) << change;
    EXPECT_DOUBLE_EQ(changes.Spheres[0].Center.X, expected.Center.X) << change;
    EXPECT_DOUBLE_EQ(changes.Spheres[0].Center.Y, expected.Center.Y) << change;
    EXPECT_DOUBLE_EQ(changes.Spheres[0].Center.Z, expected.Center.Z) << change;
    EXPECT_FLOAT_EQ(changes.Spheres[0].Radius, expected.Radius) << change;
}
} // namespace

// A row written with one changed caster input names its caster once: a new transform, a new mesh,
// or a caster switched off.
TEST_F(ExtractionFastPathTest, ARowWrittenWithAChangedCasterInputNamesItsCaster)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    Mesh mesh{};
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = 2.0f;
    v1.Position[0] = -2.0f;
    v2.Position[0] = 2.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    const MeshGPUHandle second = h.rs.GetMeshGPURegistry().RegisterSubmesh(MeshGPUKey{FixedGuid(0x35), 0}, mesh);
    ASSERT_TRUE(second.IsValid());
    ECS::Entity moved = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity remeshed = h.SpawnRenderable(10.0f, 0.0f, 0.0f);
    ECS::Entity switchedOff = h.SpawnRenderable(20.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    ExpectOneCasterSphereAfter(h, moved, "a new transform",
                               [&] { moved.Set(MakeTransformAt(0.0f, 0.0f, 1.0f)); });
    ExpectOneCasterSphereAfter(h, remeshed, "a new mesh", [&]
                               { h.world->GetComponentForWrite<MeshRenderer>(remeshed.GetHandle())->meshGpuHandleId =
                                     static_cast<uint64>(second); });
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, remeshed)].meshIndex,
              h.rs.GetMeshGPURegistry().Find(second)->gpuMeshIndex)
        << "premise: the row draws the new mesh";
    ExpectOneCasterSphereAfter(h, switchedOff, "a caster switched off", [&]
                               { h.world->GetComponentForWrite<MeshRenderer>(switchedOff.GetHandle())->shadowCasting =
                                     ShadowCasting::Off; });
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, switchedOff)].flags &
                  GameEngine::Rendering::kInstanceFlagCastsShadows,
              0u)
        << "premise: the row casts no shadow";
}

// Casters that a producer writes again at their pose on every frame wait their recent frames once, join
// the static class at the next join, and stay there: the writes change no caster input.
TEST_F(ExtractionFastPathTest, CastersWrittenAgainAtTheirPoseEveryFrameJoinTheStaticClassAndStay)
{
    constexpr int kFrames = 1100;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    std::vector<ECS::Entity> casters = SpawnRenderableGrid(h, 4);
    ASSERT_TRUE(h.PrimeToFastPath());

    int joinFrame = -1;
    uint32 rewrittenFrames = 0;
    uint32 dynamicFramesAfterJoin = 0;
    uint32 changedFramesAfterJoin = 0;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        for (ECS::Entity& caster : casters)
            WriteMover(caster, *caster.Get<Transform>(), MoverWriteOrder::DirectForward);
        h.StepFrame();
        rewrittenFrames += h.Stats().FeedPatchedCount == casters.size() ? 1u : 0u;
        const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
        const bool allStatic = AllCastersStatic(h, casters);
        if (joinFrame < 0)
        {
            joinFrame = allStatic ? frame : -1;
            continue;
        }
        dynamicFramesAfterJoin += allStatic ? 0u : 1u;
        changedFramesAfterJoin += changes.Unbounded || !changes.Spheres.empty() ? 1u : 0u;
    }
    EXPECT_EQ(rewrittenFrames, static_cast<uint32>(kFrames)) << "premise: every frame writes the rows again";
    ASSERT_GE(joinFrame, 0) << "the casters never joined the static class";
    EXPECT_LE(joinFrame, static_cast<int>(RecentlyChangedCasters::kJoinIntervalFrames))
        << "the casters join at the first join after their recent frames";
    EXPECT_EQ(dynamicFramesAfterJoin, 0u) << "a joined caster written again unchanged stays static";
    EXPECT_EQ(changedFramesAfterJoin, 0u) << "a joined caster written again unchanged changes no shadow";
}

namespace
{
// The row of `caster` without the recent flag: the row that the extraction computes.
GPUInstance ComputedRow(const ExtractionHarness& h, const ECS::Entity& caster)
{
    GPUInstance row = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, caster)];
    row.flags &= ~GameEngine::Rendering::kInstanceFlagShadowDynamic;
    return row;
}
} // namespace

// A mesh replaced in place keeps its handle and its mesh row, so a renderer written again after it gives an
// equal row. The new upload names the caster, and draws the static caster as dynamic.
TEST_F(ExtractionFastPathTest, AMeshReplacedInPlaceUnderAnEqualRowDrawsItsCasterAsDynamic)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    MeshGPURegistry& meshes = h.rs.GetMeshGPURegistry();
    const MeshGPUKey key{FixedGuid(0x36), 0};
    const MeshGPUHandle handle = meshes.RegisterSubmesh(key, TriangleMesh(1.0f));
    ASSERT_TRUE(handle.IsValid());
    ECS::Entity caster = h.world->Create();
    caster.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr = HarnessRenderer(h);
    mr.meshGpuHandleId = static_cast<uint64>(handle);
    caster.Set(mr);
    LocalBounds bounds{};
    bounds.Box.halfExtents = {2.0f, 2.0f, 2.0f};
    caster.Set(bounds);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, {caster}), 0);
    const GPUInstance before = ComputedRow(h, caster);
    const uint32 meshRow = meshes.Find(handle)->gpuMeshIndex;
    const uint64 upload = meshes.Find(handle)->uploadSeq;

    const uint64_t versionBefore = h.rs.ReadShadowCasterContentVersion(h.worldId);
    EXPECT_EQ(meshes.RegisterSubmesh(key, TriangleMesh(3.0f)), handle);
    h.world->GetComponentForWrite<MeshRenderer>(caster.GetHandle());
    h.StepFrame();
    EXPECT_EQ(meshes.Find(handle)->gpuMeshIndex, meshRow) << "premise: the mesh keeps its row";
    EXPECT_NE(meshes.Find(handle)->uploadSeq, upload) << "premise: the mesh is uploaded again";
    EXPECT_EQ(h.Stats().EscalationReasonBits,
              RenderExtractionSystem::kEscalationProbeMeshRenderer | RenderExtractionSystem::kEscalationMeshReload)
        << "premise: the frame sees the renderer write and the replace";
    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    EXPECT_GT(changes.Version, versionBefore) << "a mesh replaced in place changes its caster's shadow";
    EXPECT_FALSE(changes.Unbounded) << "the row names its caster: the other lights keep their maps";
    EXPECT_EQ(changes.Spheres.size(), 1u);
    const GPUInstance after = ComputedRow(h, caster);
    EXPECT_EQ(std::memcmp(&after, &before, sizeof(GPUInstance)), 0) << "premise: the row is written equal";
    EXPECT_FALSE(AllCastersStatic(h, {caster})) << "a changed caster draws as dynamic";
}

// A caster that waits to join and whose mesh is replaced in place waits its recent frames again from the replacement,
// as a move does: the static layers do not take the caster while its mesh changes.
TEST_F(ExtractionFastPathTest, AMeshReplacedInPlaceUnderAWaitingCasterStartsItsRecentFramesAgain)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    MeshGPURegistry& meshes = h.rs.GetMeshGPURegistry();
    const MeshGPUKey key{FixedGuid(0x38), 0};
    const MeshGPUHandle handle = meshes.RegisterSubmesh(key, TriangleMesh(1.0f));
    ASSERT_TRUE(handle.IsValid());
    ECS::Entity caster = h.world->Create();
    caster.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr = HarnessRenderer(h);
    mr.meshGpuHandleId = static_cast<uint64>(handle);
    caster.Set(mr);
    LocalBounds bounds{};
    bounds.Box.halfExtents = {2.0f, 2.0f, 2.0f};
    caster.Set(bounds);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    // The last frame stepped is a join frame: the run is a multiple of kJoinIntervalFrames.
    ASSERT_GT(StepUntilStatic(h, {caster}), 0);
    constexpr uint32 kInterval = RecentlyChangedCasters::kJoinIntervalFrames;
    constexpr uint32 kReplaceRun = kInterval - 60u; // inside the recent frames of the next join
    uint32 run = 0;
    caster.Set(MakeTransformAt(0.0f, 0.0f, 1.0f));
    h.StepFrame();
    ++run;
    ASSERT_FALSE(AllCastersStatic(h, {caster})) << "premise: the moved caster waits";
    while (run + 1u < kReplaceRun)
    {
        h.StepFrame();
        ++run;
    }
    EXPECT_EQ(meshes.RegisterSubmesh(key, TriangleMesh(3.0f)), handle);
    h.world->GetComponentForWrite<MeshRenderer>(caster.GetHandle());
    h.StepFrame();
    ++run;
    while (run < kInterval)
    {
        h.StepFrame();
        ++run;
    }
    EXPECT_FALSE(AllCastersStatic(h, {caster}))
        << "the caster joined " << kInterval - kReplaceRun << " frames after its mesh changed";
    EXPECT_EQ(StepUntilStatic(h, {caster}), static_cast<int>(kInterval)) << "it joins at the next join";
}

// A mesh replaced in place under an animated carrier names the carrier, although its row is written equal.
TEST_F(ExtractionFastPathTest, AMeshReplacedInPlaceUnderAnAnimatedCarrierRedrawsItsShadow)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    auto& skStore = SkeletonStore::Instance();
    const uint32 skeletonId = skStore.CreateSkeleton(1);
    ASSERT_NE(skeletonId, 0u);
    const uint32 runtimeId = skStore.CreateRuntime(skeletonId);
    auto* runtime = skStore.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    runtime->CompactSkinMatrices.Write().resize(12, 0.0f);
    runtime->SetAtlasPaletteOffset(64u);

    MeshGPURegistry& meshes = h.rs.GetMeshGPURegistry();
    const MeshGPUKey key{FixedGuid(0x37), 0};
    const MeshGPUHandle handle = meshes.RegisterSubmesh(key, TriangleMesh(1.0f));
    ASSERT_TRUE(handle.IsValid());
    ECS::Entity carrier = h.world->Create();
    carrier.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr = HarnessRenderer(h);
    mr.meshGpuHandleId = static_cast<uint64>(handle);
    carrier.Set(mr);
    SkinnedMeshRenderer smr{};
    smr.skeletonId = skeletonId;
    carrier.Set(smr);
    SkeletonRef skelRef{};
    skelRef.skeletonId = skeletonId;
    skelRef.runtimeId = runtimeId;
    carrier.Set(skelRef);
    AnimatorRef anim{};
    anim.ClipIndex = 1;
    carrier.Set(anim);
    LocalBounds bounds{};
    bounds.Box.halfExtents = {2.0f, 2.0f, 2.0f};
    carrier.Set(bounds);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    const GPUInstance before = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, carrier)];
    ASSERT_EQ(before.skinPaletteOffset, 64u) << "premise: the carrier draws an animated palette";

    const uint64_t versionBefore = h.rs.ReadShadowCasterContentVersion(h.worldId);
    EXPECT_EQ(meshes.RegisterSubmesh(key, TriangleMesh(3.0f)), handle);
    WriteMover(carrier, *carrier.Get<Transform>(), MoverWriteOrder::DirectForward);
    h.StepFrame();
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationMeshReload, 0u);
    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    EXPECT_GT(changes.Version, versionBefore) << "the carrier's shadow changed with its mesh";
    EXPECT_FALSE(changes.StaticUnbounded()) << "the static layers of the other casters keep";
    EXPECT_FALSE(changes.Spheres.empty()) << "the row names the carrier";
    const GPUInstance after = h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, carrier)];
    EXPECT_EQ(std::memcmp(&after, &before, sizeof(GPUInstance)), 0) << "premise: the row is written equal";
}

// A row override edit in a frame that writes the row again equal: the far decision of the shadow slices reads the
// far sphere, so a changed far sphere names the caster.
TEST_F(ExtractionFastPathTest, AFarSphereEditedWithAnEqualRowWriteNamesItsCaster)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity part = h.SpawnRenderable(4.0f, 0.0f, 2.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    MeshGPURegistry& meshes = h.rs.GetMeshGPURegistry();
    MeshGPURowOverride grouped;
    grouped.FarTerms = 0x4E003C00u;
    const MeshGPUHandle groupedRow = meshes.AcquireDerivedRow(h.meshHandle, grouped);
    ASSERT_TRUE(groupedRow.IsValid());
    const Mathematics::Vector3 farCenter(0.0f, 3.0f, 0.0f);
    constexpr float kFarRadius = 6.0f;
    InstanceRowOverrides overrides;
    overrides.Assign({{part.GetHandle(), groupedRow, farCenter, kFarRadius, -1.5f}});
    h.world->SetSingleton(InstanceRowOverridesState{&overrides});
    ASSERT_TRUE(h.PrimeToFastPath());
    const GPUInstance before = ComputedRow(h, part);

    ExpectOneCasterSphereAfter(h, part, "a far sphere edited with an equal row write", [&]
                               {
                                   overrides.Assign({{part.GetHandle(), groupedRow, farCenter, kFarRadius, -0.5f}});
                                   WriteMover(part, *part.Get<Transform>(), MoverWriteOrder::DirectForward);
                               });
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationRowOverrides, 0u);
    const GPUInstance after = ComputedRow(h, part);
    EXPECT_EQ(std::memcmp(&after, &before, sizeof(GPUInstance)), 0) << "premise: the row is written equal";
    EXPECT_EQ(h.rs.GetGPUScene()->GetFarSpheres()[SlotOfEntity(h, part)].lodBias, -0.5f)
        << "premise: the far sphere changed";
    meshes.ReleaseDerivedRow(groupedRow);
}

// A full-lane frame drops only the static layers its casters touch: a static change outside
// a kept cascade's footprint leaves its layer, and one inside drops it.
TEST_F(ExtractionFastPathTest, AFullLaneFrameDropsOnlyTheStaticLayersItsCastersTouch)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity inside = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity outside = h.SpawnRenderable(100.0f, 0.0f, 0.0f);
    ECS::Entity firstReceiver = SpawnReceiverOnly(h, 200.0f);
    ECS::Entity secondReceiver = SpawnReceiverOnly(h, 220.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, {inside, outside}), 0);

    CascadeShadowCache cache;
    const Mathematics::Matrix4x4 footprint = CascadeFootprint(10.0f);
    constexpr uint32_t kView = 1;
    constexpr uint32_t kKept = CascadeShadowCache::kDepthSlotBase;
    const auto staticEpoch = [&]
    {
        return cache
            .TrackCasterChanges(kView, kKept, CascadeFitInputs(h.worldId, footprint),
                                h.rs.ReadShadowCasterChanges(h.worldId), {})
            .Static;
    };
    const uint64_t kept = staticEpoch();

    firstReceiver.SetEnabled(false);
    outside.Set(MakeTransformAt(100.0f, 5.0f, 0.0f));
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 0u);
    ASSERT_FALSE(h.rs.ReadShadowCasterChanges(h.worldId).StaticUnbounded());
    EXPECT_EQ(staticEpoch(), kept) << "a static change outside the footprint keeps the layer";

    secondReceiver.SetEnabled(false);
    inside.Set(MakeTransformAt(0.0f, 1.0f, 0.0f));
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_GT(staticEpoch(), kept) << "a static change inside the footprint drops the layer";
}

namespace
{
// Gives `caster` a one-joint skeleton: its row is dynamic from the next extraction on.
void MakeSkinned(ExtractionHarness& h, ECS::Entity& caster)
{
    auto& skStore = SkeletonStore::Instance();
    const uint32 skeletonId = skStore.CreateSkeleton(1);
    ASSERT_NE(skeletonId, 0u);
    SkinnedMeshRenderer smr{};
    smr.skeletonId = skeletonId;
    caster.Set(smr);
    SkeletonRef skelRef{};
    skelRef.skeletonId = skeletonId;
    skelRef.runtimeId = skStore.CreateRuntime(skeletonId);
    caster.Set(skelRef);
    h.world->ProcessCommands();
}

// The static epoch of a kept cascade over +/- 10 units around the origin, after this frame's caster changes.
uint64_t KeptStaticEpoch(ExtractionHarness& h, CascadeShadowCache& cache)
{
    return cache
        .TrackCasterChanges(1, CascadeShadowCache::kDepthSlotBase, CascadeFitInputs(h.worldId, CascadeFootprint(10.0f)),
                            h.rs.ReadShadowCasterChanges(h.worldId), {})
        .Static;
}
} // namespace

// A skinned unit that hides and shows again was never in a static layer: both changes are dynamic.
TEST_F(ExtractionFastPathTest, ACasterThatHidesOrShowsWhileDynamicKeepsTheStaticLayer)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity unit = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    MakeSkinned(h, unit);
    ASSERT_TRUE(h.PrimeToFastPath());
    CascadeShadowCache cache;
    const uint64_t kept = KeptStaticEpoch(h, cache);

    unit.SetEnabled(false);
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_EQ(KeptStaticEpoch(h, cache), kept) << "a dynamic caster that hides drops no static layer";

    unit.SetEnabled(true);
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 0u);
    const ShadowCasterChangeSet shown = h.rs.ReadShadowCasterChanges(h.worldId);
    ASSERT_FALSE(shown.Spheres.empty()) << "the unit that shows again is named";
    for (const ShadowCasterChangeSphere& sphere : shown.Spheres)
        EXPECT_EQ(sphere.Class, ShadowCasterClass::Dynamic) << "a caster shown already dynamic is a dynamic change";
    EXPECT_EQ(KeptStaticEpoch(h, cache), kept) << "a dynamic caster that shows again drops no static layer";
}

// A caster that turns dynamic leaves the static layer. One that turns static changed: it enters
// the static layer only when it is still for its recent frames.
TEST_F(ExtractionFastPathTest, ACasterThatChangesItsClassLeavesTheStaticLayerAndJoinsItWhenStill)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity caster = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, {caster}), 0);
    CascadeShadowCache cache;
    const uint64_t kept = KeptStaticEpoch(h, cache);

    MakeSkinned(h, caster);
    h.StepFrame();
    const uint64_t left = KeptStaticEpoch(h, cache);
    EXPECT_GT(left, kept) << "a caster that turns dynamic leaves the static layer";

    h.world->RemoveComponentImmediate<SkeletonRef>(caster.GetHandle());
    h.world->RemoveComponentImmediate<SkinnedMeshRenderer>(caster.GetHandle());
    h.StepFrame();
    EXPECT_EQ(KeptStaticEpoch(h, cache), left) << "a caster that turns static is dynamic while it changed recently";
    ASSERT_GE(StepUntilStatic(h, {caster}), 0);
    EXPECT_GT(KeptStaticEpoch(h, cache), left) << "a still caster enters the static layer";
}

// A static caster that starts to move leaves the static layer once; its further moves are dynamic.
// It joins the static class again when it is still for its recent frames. No flip restarts its TAA history.
TEST_F(ExtractionFastPathTest, AMovedCasterIsDynamicUntilItIsStillForItsRecentFrames)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity caster = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity receiver = SpawnReceiverOnly(h, 200.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, {caster}), 0);
    const uint32 slot = SlotOfEntity(h, caster);
    const GPUScene& scene = *h.rs.GetGPUScene();
    const uint32 stamp = scene.GetInstanceContinuityStamp(slot);
    CascadeShadowCache cache;
    const uint64_t kept = KeptStaticEpoch(h, cache);

    // A full-lane frame: the prepare's continuity test sees the move.
    receiver.SetEnabled(false);
    caster.Set(MakeTransformAt(0.0f, 1.0f, 0.0f));
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 0u);
    const uint64_t left = KeptStaticEpoch(h, cache);
    EXPECT_GT(left, kept) << "a static caster that starts to move leaves the static layer";
    EXPECT_NE(scene.GetInstances()[slot].flags & GameEngine::Rendering::kInstanceFlagShadowDynamic, 0u)
        << "a caster that just moved is dynamic";
    for (int step = 2; step < 6; ++step)
    {
        caster.Set(MakeTransformAt(0.0f, static_cast<float>(step), 0.0f));
        h.StepFrame();
        EXPECT_EQ(KeptStaticEpoch(h, cache), left) << "move " << step << " of a dynamic caster drops nothing";
    }

    EXPECT_GE(StepUntilStatic(h, {caster}), static_cast<int>(RecentlyChangedCasters::kRecentlyChangedFrames))
        << "a caster stays dynamic for its recent frames";
    EXPECT_GT(KeptStaticEpoch(h, cache), left) << "the join is a static change";
    EXPECT_EQ(scene.GetInstanceContinuityStamp(slot), stamp) << "a class flip keeps the instance's TAA history";
}

// A new caster appears dynamic, so it drops no static layer, and joins when still for its recent frames.
TEST_F(ExtractionFastPathTest, ANewCasterIsDynamicForItsRecentFrames)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity wall = h.SpawnRenderable(5.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, {wall}), 0);
    CascadeShadowCache cache;
    const uint64_t kept = KeptStaticEpoch(h, cache);

    const ECS::Entity spawned = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    h.StepFrame();
    EXPECT_NE(h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, spawned)].flags &
                  GameEngine::Rendering::kInstanceFlagShadowDynamic,
              0u)
        << "a new caster is dynamic";
    EXPECT_EQ(KeptStaticEpoch(h, cache), kept) << "a caster that appears dynamic drops no static layer";
    EXPECT_GE(StepUntilStatic(h, {spawned}), static_cast<int>(RecentlyChangedCasters::kRecentlyChangedFrames))
        << "a new caster stays dynamic for its recent frames";
}

// Casters that come to rest at different times join the static class on one frame, with one drop.
TEST_F(ExtractionFastPathTest, CastersThatComeToRestAtDifferentTimesJoinTogetherWithOneDrop)
{
    constexpr int kMoveGap = 40;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const std::vector<ECS::Entity> casters{h.SpawnRenderable(-2.0f, 0.0f, 0.0f), h.SpawnRenderable(0.0f, 0.0f, 0.0f),
                                           h.SpawnRenderable(2.0f, 0.0f, 0.0f)};
    ASSERT_TRUE(h.PrimeToFastPath());
    // The casters joined on this frame, so the next join is a whole interval away.
    ASSERT_GE(StepUntilStatic(h, casters), 0);
    CascadeShadowCache cache;
    KeptStaticEpoch(h, cache);
    for (size_t c = 0; c < casters.size(); ++c)
    {
        ECS::Entity caster = casters[c];
        caster.Set(MakeTransformAt(-2.0f + 2.0f * static_cast<float>(c), 1.0f, 0.0f));
        for (int frame = 0; frame < kMoveGap; ++frame)
        {
            h.StepFrame();
            KeptStaticEpoch(h, cache);
        }
    }

    uint64_t epoch = KeptStaticEpoch(h, cache);
    uint32_t drops = 0;
    std::vector<int> joinedOn(casters.size(), -1);
    const int frames = static_cast<int>(RecentlyChangedCasters::kJoinIntervalFrames);
    for (int frame = 1; frame <= frames && std::count(joinedOn.begin(), joinedOn.end(), -1) > 0; ++frame)
    {
        h.StepFrame();
        const uint64_t now = KeptStaticEpoch(h, cache);
        drops += now != epoch ? 1u : 0u;
        epoch = now;
        for (size_t c = 0; c < casters.size(); ++c)
            if (joinedOn[c] < 0 && (h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, casters[c])].flags &
                                    GameEngine::Rendering::kInstanceFlagShadowDynamic) == 0u)
                joinedOn[c] = frame;
    }
    ASSERT_NE(joinedOn.back(), -1) << "the last caster to come to rest joins within one interval";
    EXPECT_EQ(joinedOn[0], joinedOn.back()) << "the first caster to come to rest waits for the others";
    EXPECT_EQ(joinedOn[1], joinedOn.back());
    EXPECT_EQ(drops, 1u) << "one static layer drop for all the casters that join";
}

// A caster that moves again soon after each join doubles its recent frames until it stays dynamic,
// so it stops dropping the static layer twice a cycle.
TEST_F(ExtractionFastPathTest, ACasterThatMovesSoonAfterEachJoinEndsUpDynamic)
{
    // Still for longer than its first recent frames, and back in motion within one interval of each join.
    constexpr int kPeriod = static_cast<int>(RecentlyChangedCasters::kJoinIntervalFrames +
                                             RecentlyChangedCasters::kRecentlyChangedFrames / 2u);
    constexpr int kCycles = 20;
    constexpr int kLateCycles = 4;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity caster = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, {caster}), 0);
    CascadeShadowCache cache;
    uint64_t epoch = KeptStaticEpoch(h, cache);
    uint32_t lateDrops = 0;
    for (int cycle = 0; cycle < kCycles; ++cycle)
    {
        caster.Set(MakeTransformAt(0.0f, 1.0f + static_cast<float>(cycle % 2), 0.0f));
        for (int frame = 0; frame < kPeriod; ++frame)
        {
            h.StepFrame();
            const uint64_t now = KeptStaticEpoch(h, cache);
            lateDrops += cycle >= kCycles - kLateCycles && now != epoch ? 1u : 0u;
            epoch = now;
        }
    }
    EXPECT_NE(h.rs.GetGPUScene()->GetInstances()[SlotOfEntity(h, caster)].flags &
                  GameEngine::Rendering::kInstanceFlagShadowDynamic,
              0u)
        << "the caster ends up dynamic";
    EXPECT_EQ(lateDrops, 0u) << "and the static layer holds";
}

// A caster hidden or destroyed while it waits to join is forgotten: the join changes nothing for its row.
TEST_F(ExtractionFastPathTest, ACasterHiddenOrDestroyedWhileWaitingToJoinIsNotJoined)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    ECS::Entity hidden = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity destroyed = h.SpawnRenderable(2.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, {hidden, destroyed}), 0);

    hidden.Set(MakeTransformAt(0.0f, 1.0f, 0.0f));
    destroyed.Set(MakeTransformAt(2.0f, 1.0f, 0.0f));
    h.StepFrame();
    hidden.SetEnabled(false);
    h.world->DestroyEntityImmediate(destroyed.GetHandle());
    h.StepFrame();
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint64_t version = h.rs.ReadShadowCasterContentVersion(h.worldId);
    for (uint32_t frame = 0; frame < RecentlyChangedCasters::kJoinIntervalFrames; ++frame)
        h.StepFrame();
    EXPECT_EQ(h.rs.ReadShadowCasterContentVersion(h.worldId), version)
        << "a join changes no shadow for a hidden or destroyed caster";
    g_ReleaseScene = nullptr;
}

// A static caster whose mesh is replaced in place, with equal bounds and no write to the entity, drops the kept
// static layers that it reaches in that frame. A frame with no replace tells no reader.
TEST_F(ExtractionFastPathTest, AMeshReplacedInPlaceRedrawsTheShadowsOfACasterThatNothingWrites)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity caster = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_GE(StepUntilStatic(h, {caster}), 0);
    MeshGPURegistry& registry = h.rs.GetMeshGPURegistry();
    uint32_t notifications = 0;
    auto subscription = registry.SubscribeReload([&](const GUID&) { ++notifications; });
    CascadeShadowCache cache;
    const uint64_t kept = KeptStaticEpoch(h, cache);
    const uint64_t version = h.rs.ReadShadowCasterContentVersion(h.worldId);

    // The harness triangle split in two at the middle of its base: other content in the same box.
    Mesh split{};
    Vertex top{}, left{}, right{}, middle{};
    top.Position[1] = 1.0f;
    left.Position[0] = -1.0f;
    left.Position[1] = -1.0f;
    right.Position[0] = 1.0f;
    right.Position[1] = -1.0f;
    middle.Position[1] = -1.0f;
    top.Normal[2] = left.Normal[2] = right.Normal[2] = middle.Normal[2] = 1.0f;
    split.Vertices = {top, left, right, middle};
    split.Indices = {0, 1, 3, 0, 3, 2};
    const uint32_t meshRow = registry.Find(h.meshHandle)->gpuMeshIndex;
    for (int frame = 0; frame < 4; ++frame)
        h.StepFrame();
    ASSERT_EQ(notifications, 0u) << "a frame with no replace tells no reader";

    ASSERT_EQ(registry.RegisterSubmesh({FixedGuid(0x11), 0}, split), h.meshHandle);
    ASSERT_EQ(registry.Find(h.meshHandle)->gpuMeshIndex, meshRow) << "the replace keeps the mesh row";
    EXPECT_EQ(notifications, 1u) << "a replace of the content tells every reader once";
    h.StepFrame();
    const ShadowCasterChangeSet changes = h.rs.ReadShadowCasterChanges(h.worldId);
    EXPECT_GT(changes.Version, version) << "the caster's shadow changed with its mesh";
    EXPECT_FALSE(changes.Unbounded) << "the row names its caster: a light that it does not reach keeps its map";
    EXPECT_EQ(changes.Spheres.size(), 1u);
    EXPECT_GT(KeptStaticEpoch(h, cache), kept) << "the kept static layer drops the old shape";
}

// ---------------------------------------------------------------------------
// T14 — multi-step window (editor passive refresh): a second extraction run
// within one swap window is all no-ops and replays submissions per step.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, MultiStepWindowIsIdempotent)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    e.Set(MakeTransformAt(0.0f, 5.0f, 0.0f));
    h.world->ProcessCommands();
    h.hierarchy.Update(*h.world, kDt);

    // Step 1 of the window: patches the mover.
    h.extraction->Update(*h.world, kDt);
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().FeedPatchedCount, 1u);
    EXPECT_EQ(h.Stats().SubmissionCount, 1u);

    // Step 2, same window (no swap): re-delivery is a Version-equal no-op;
    // submissions are still submitted for the step.
    h.extraction->Update(*h.world, kDt);
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().FeedPatchedCount, 0u);
    EXPECT_EQ(h.Stats().SubmissionCount, 1u);

    auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    EXPECT_FLOAT_EQ(h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex].transform.Data()[13],
                    5.0f);
    h.world->SwapComponentDirtyFeed();
    ASSERT_TRUE(h.PrimeToFastPath());
}

TEST_F(ExtractionFastPathTest, DirtyBatchDeduplicatesHandlesAndGrantsOnlyActualWrites)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    std::vector<ECS::Entity> entities;
    for (int i = 0; i < 12; ++i)
        entities.push_back(h.SpawnRenderable(static_cast<float>(i), 0.0f, 0.0f));
    // Keep an idle renderer in a separate archetype so another entity's
    // legitimate chunk-level stamp cannot hide an accidental idle write grant.
    entities.back().Set(LocalBounds{});
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame(); // drain bootstrap feed entries

    const auto before = h.rs.GetGPUScene()->GetInstances();
    constexpr int moverIndices[] = {1, 5, 9};
    for (const int i : moverIndices)
        entities[i].Set(MakeTransformAt(static_cast<float>(i), 8.0f, 0.0f));
    h.world->ProcessCommands();
    h.hierarchy.Update(*h.world, kDt);

    // Interleave duplicates, stale generations of live indices, invalid handles,
    // and live static renderers. Candidate order must not affect motion history
    // or let a stale generation suppress the live handle sharing its index.
    const auto transformType = GetComponentTypeId<WorldTransform>();
    for (int repeat = 0; repeat < 4; ++repeat)
    {
        h.world->EmitComponentDirty(transformType, EntityHandle{});
        for (int i = static_cast<int>(entities.size()) - 1; i >= 0; --i)
        {
            const auto handle = entities[i].GetHandle();
            h.world->EmitComponentDirty(transformType,
                                        EntityHandle(handle.Index, static_cast<EntityVersion>(handle.Version ^ 1u)));
            h.world->EmitComponentDirty(transformType, handle);
        }
    }
    const auto bridgeType = GetComponentTypeId<MeshGPUData>();
    const auto idleHandle = entities.back().GetHandle();
    const uint64 idleStamp = h.world->GetEntityColumnVersion(idleHandle, bridgeType);
    const uint64 readStamp = h.world->GetEntityColumnVersion(idleHandle, transformType);
    const uint64 stampsBefore = h.world->GetColumnStampCount();
    h.extraction->Update(*h.world, kDt);
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(h.Stats().FeedPatchedCount, 3u);
    // The three movers share one chunk, and the batch stamps a same-chunk run
    // once; the idle entity's versions below show no grant reached it.
    EXPECT_EQ(h.world->GetColumnStampCount() - stampsBefore, 1u);
    EXPECT_EQ(h.world->GetEntityColumnVersion(idleHandle, bridgeType), idleStamp);
    EXPECT_EQ(h.world->GetEntityColumnVersion(idleHandle, transformType), readStamp);

    for (int i = 0; i < static_cast<int>(entities.size()); ++i)
    {
        const auto* bridge = h.world->GetComponent<MeshGPUData>(entities[i].GetHandle());
        ASSERT_NE(bridge, nullptr);
        const uint32 slot = bridge->instanceIndex;
        const auto& actual = h.rs.GetGPUScene()->GetInstances()[slot];
        const bool moving = i == 1 || i == 5 || i == 9;
        if (moving)
        {
            EXPECT_FLOAT_EQ(actual.transform.Data()[13], 8.0f);
            EXPECT_EQ(std::memcmp(actual.prevTransform.Data(), before[slot].transform.Data(),
                                  sizeof(float) * 16), 0);
            EXPECT_TRUE(bridge->LastPrevDiffers);
        }
        else
            EXPECT_EQ(std::memcmp(&actual, &before[slot], sizeof(GPUInstance)), 0);
    }

    const uint64 stampsAfter = h.world->GetColumnStampCount();
    h.extraction->Update(*h.world, kDt); // same window: no early settle or grants
    EXPECT_EQ(h.Stats().FeedPatchedCount, 0u);
    EXPECT_EQ(h.world->GetColumnStampCount(), stampsAfter);

    h.world->SwapComponentDirtyFeed();
    h.StepFrame(); // next window: each stopped mover settles exactly once
    EXPECT_EQ(h.Stats().FeedPatchedCount, 3u);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FeedPatchedCount, 0u);
}

// ---------------------------------------------------------------------------
// S0 composition assertion: the stats surface publishes the composition
// counts the bench post-processing asserts on ("residual ~= CLEANUP" only
// holds for particle/volume/ocean-free scenes), and they respond to content.
// ---------------------------------------------------------------------------
TEST_F(ExtractionFastPathTest, CompositionCountsPublishedForResidualAttribution)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    h.StepFrame();
    EXPECT_EQ(h.Stats().ParticleEmitterCount, 0u);
    EXPECT_EQ(h.Stats().VolumeCount, 0u);
    EXPECT_EQ(h.Stats().OceanCount, 0u);

    // Positive control: an enabled ocean flips its count (and the digest —
    // the ocean term is re-added per frame on both lanes).
    const uint64 digestBefore = h.rs.GetWorldRenderContentDigest(h.worldId);
    ECS::Entity ocean = h.world->Create();
    ocean.Set(OceanRenderer{});
    h.world->ProcessCommands();
    h.StepFrame();
    EXPECT_EQ(h.Stats().OceanCount, 1u);
    EXPECT_NE(h.rs.GetWorldRenderContentDigest(h.worldId), digestBefore);

    // Positive control: an emitter running the default stack (eight particles a second) is counted,
    // with the particles its simulation keeps alive and the simulation's own time.
    ECS::Entity emitter = h.world->Create();
    emitter.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    emitter.Set(ParticleEmitter3D{});
    h.world->ProcessCommands();
    for (int frame = 0; frame < 30; ++frame)
        h.StepFrame();
    EXPECT_EQ(h.Stats().ParticleEmitterCount, 1u);
    EXPECT_GT(h.Stats().LiveParticles, 0u);
    EXPECT_GT(h.Stats().ParticleSimulationMs, 0.0f);
}

// Moving particles change a view's pixels without moving an instance or advancing a content
// epoch, so extraction reports unversioned motion for each view that draws them, and the TAA
// certification reads the report as a mover. A view whose frustum holds none of them, and a view
// of particles frozen by a paused emitter, report nothing.
TEST_F(ExtractionFastPathTest, MovingParticlesReportUnversionedMotionForTheViewsThatDrawThem)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    // A second view of the same world whose clip volume is 100 units to the side.
    CameraData away = MakeIdentityCamera();
    away.viewProj[3][0] = 100.0f;
    const CameraId awayCamera = h.rs.Views().AllocateCamera("AwayCamera");
    h.rs.Views().SetCameraData(awayCamera, ::GameEngine::Tests::TestCameraWithEye(away), kIdentityCameraRanges);
    const ViewId awayView = h.rs.Views().AllocateView("AwayView", awayCamera);
    h.rs.Views().SetViewWorldId(awayView, h.worldId);
    const auto step = [&h]
    {
        h.rs.BeginWorldDrawFrame();
        h.StepFrame();
    };

    step();
    EXPECT_FALSE(h.rs.HasUnversionedMotion(h.viewId)) << "no emitter: nothing moves unversioned";

    ECS::Entity emitter = h.world->Create();
    emitter.Set(MakeTransformAt(0.0f, -0.9f, 0.5f));
    emitter.Set(ParticleEmitter3D{});
    h.world->ProcessCommands();
    for (int frame = 0; frame < 30; ++frame)
        step();
    ASSERT_GT(h.Stats().LiveParticles, 0u) << "positive control: the emitter must be alive";
    // This harness compiles no shaders: give the particle material the stand-in pipeline and
    // GPUScene slot the harness's own material has, so the particles are drawn.
    h.rs.Materials().Registry().ForEachMutable(
        [](const GUID&, Material& material)
        {
            if (material.GetGraphicsPipelineId().IsValid())
                return;
            Material::TestFactory::SetGraphicsPipelineId(material, Rendering::GraphicsPipelineId{1u});
            Material::TestFactory::SetGpuSceneMaterialIndex(material, 1u);
        });
    step();
    EXPECT_TRUE(h.rs.HasUnversionedMotion(h.viewId)) << "the view draws moving particles";
    EXPECT_FALSE(h.rs.HasUnversionedMotion(awayView)) << "no particle survives this view's frustum";

    ParticlePlayback paused{};
    paused.Paused = true;
    emitter.Set(paused);
    h.world->ProcessCommands();
    step();
    step();
    ASSERT_GT(h.Stats().LiveParticles, 0u) << "a paused emitter keeps its particles";
    EXPECT_FALSE(h.rs.HasUnversionedMotion(h.viewId)) << "frozen particles do not move";

    emitter.Set(ParticlePlayback{});
    h.world->ProcessCommands();
    step();
    EXPECT_TRUE(h.rs.HasUnversionedMotion(h.viewId)) << "the first frame after the pause moves again";
}

// A renderer left at its defaults sorts every particle by its own depth, across emitters: two emitters
// at one origin, each with its own material, interleave in the view's draws instead of drawing one
// after the other.
TEST_F(ExtractionFastPathTest, DefaultParticleDrawOrderInterleavesEmittersByParticleDepth)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    for (uint32 index = 0; index < 2; ++index)
    {
        ECS::Entity emitter = h.world->Create();
        // Inside the harness camera's unit clip volume while the particles rise for a second.
        emitter.Set(MakeTransformAt(0.0f, -0.9f, 0.5f));
        ParticleEmitter3D settings{};
        settings.Seed = 11u + index;
        emitter.Set(settings);
        ParticleRenderer renderer{};
        renderer.Lighting = index == 0 ? ParticleLightingMode::Unlit : ParticleLightingMode::Lit;
        emitter.Set(renderer);
    }
    h.world->ProcessCommands();
    for (int frame = 0; frame < 60; ++frame)
        h.StepFrame();
    ASSERT_EQ(h.Stats().ParticleEmitterCount, 2u);
    ASSERT_GT(h.Stats().LiveParticles, 8u);
    // This harness compiles no shaders: give the particle materials the stand-in pipeline and GPUScene
    // slot the harness's own material has, so their particles reach the draw stream.
    uint32 materialIndex = 1;
    h.rs.Materials().Registry().ForEachMutable(
        [&materialIndex](const GUID&, Material& material)
        {
            if (material.GetGraphicsPipelineId().IsValid())
                return;
            Material::TestFactory::SetGraphicsPipelineId(material, Rendering::GraphicsPipelineId{1u});
            Material::TestFactory::SetGpuSceneMaterialIndex(material, materialIndex++);
        });
    ASSERT_EQ(materialIndex, 3u) << "one material per emitter";
    h.StepFrame();
    h.rs.EmitProducerForwardCommandsForView(h.viewId);
    const auto commands = h.rs.GetLateForwardCommands(h.viewId);
    ASSERT_FALSE(commands.empty()) << "positive control: the particles must reach the view";
    EXPECT_GT(commands.size(), 2u) << "one run per emitter means the particles were not sorted by their own depth";
}

// The view's particles reach the pass farthest first. Two emitters whose particles do not overlap in
// depth draw as one run each, the farther emitter's run first, whatever order they were created in
// (the nearer one first here). The identity camera makes view depth the world z.
TEST_F(ExtractionFastPathTest, TheFartherEmittersParticlesDrawFirst)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const float depths[] = {0.2f, 0.8f};
    for (uint32 index = 0; index < 2; ++index)
    {
        ECS::Entity emitter = h.world->Create();
        emitter.Set(MakeTransformAt(0.0f, -0.9f, depths[index]));
        ParticleEmitter3D settings{};
        settings.Seed = 21u + index;
        emitter.Set(settings);
        ParticleRenderer renderer{};
        renderer.Lighting = index == 0 ? ParticleLightingMode::Lit : ParticleLightingMode::Unlit;
        emitter.Set(renderer);
    }
    h.world->ProcessCommands();
    for (int frame = 0; frame < 20; ++frame)
        h.StepFrame();
    uint32 materialIndex = 1;
    h.rs.Materials().Registry().ForEachMutable(
        [&materialIndex](const GUID&, Material& material)
        {
            if (material.GetGraphicsPipelineId().IsValid())
                return;
            Material::TestFactory::SetGraphicsPipelineId(material, Rendering::GraphicsPipelineId{1u});
            Material::TestFactory::SetGpuSceneMaterialIndex(material, materialIndex++);
        });
    ASSERT_EQ(materialIndex, 3u) << "one material per emitter";
    h.StepFrame();
    h.rs.EmitProducerForwardCommandsForView(h.viewId);
    const auto commands = h.rs.GetLateForwardCommands(h.viewId);
    ASSERT_EQ(commands.size(), 2u) << "positive control: one run per emitter, their particles apart in depth";
    ASSERT_NE(commands.front().Material, nullptr);
    ASSERT_NE(commands.back().Material, nullptr);
    EXPECT_EQ(commands.front().Material->GetLightingModel(), Rendering::LightingModel::kUnlit)
        << "the farther (unlit) emitter's particles must draw first";
    EXPECT_NE(commands.back().Material->GetLightingModel(), Rendering::LightingModel::kUnlit)
        << "the nearer (lit) emitter's particles must draw last";
}

namespace
{
// One particle that stays where it is born: 1 mm across, so its cull sphere has the 1 cm floor, and a
// point light of range 1 m.
constexpr std::string_view kStillLitParticleStack =
    R"({"version":1,"entryPhase":1,"lifetime":100,"phases":[{"id":1,"label":"Spawn","processors":[)"
    R"({"type":"emitBurst","id":2,"stage":"emission","parameters":{"count":1}},)"
    R"({"type":"property","id":3,"stage":"birth","parameters":{"target":"size","operation":"set","value":[)"
    R"({"mode":"constant","value":0.001}]}},)"
    R"({"type":"light","id":4,"stage":"update"}]}]})";

struct StillParticleView
{
    bool Drawn = false;
    std::vector<Mathematics::WorldPosition> Lights;
};

// One frame in the order the schedule runs it: the hierarchy, then the simulation, then the extraction.
void StepWithSimulation(ExtractionHarness& h, Particles::ParticleSimulationSystem& simulation)
{
    h.rs.BeginWorldDrawFrame();
    h.world->ProcessCommands();
    h.hierarchy.Update(*h.world, kDt);
    simulation.Update(*h.world, kDt);
    h.extraction->Update(*h.world, kDt);
    h.world->SwapComponentDirtyFeed();
}

// The view of one still particle at `emitter` from a camera at `eye` that looks along +Z. The renderer
// thins every particle farther than 9.995 m from the camera and keeps every one nearer than 9.99 m.
StillParticleView ViewOneStillParticle(Rendering::IDevice* device, const Mathematics::WorldPosition& emitter, const Vector3& eye)
{
    AssetManager assets;
    const GUID stack = GUID::Generate();
    auto asset = std::make_shared<Particles::ParticleStackAsset>(stack, "still.particlestack");
    const std::vector<uint8> bytes(kStillLitParticleStack.begin(), kStillLitParticleStack.end());
    EXPECT_TRUE(asset->LoadFromData(bytes));
    assets.RegisterLoadedAsset(stack, asset);
    auto particles = std::make_shared<Particles::ParticleWorldState>();
    particles->Assets = &assets;
    Particles::ParticleSimulationSystem simulation(particles);

    ExtractionHarness h;
    StillParticleView result;
    if (!h.Initialize(device, true))
    {
        ADD_FAILURE() << "the extraction harness did not start";
        return result;
    }
    h.extraction = std::make_unique<RenderExtractionSystem>(&h.rs, particles);
    CameraData camera{};
    camera.view = Mathematics::MakeTranslation(Vector3{-eye.x, -eye.y, -eye.z});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    camera.cameraPos = {eye.x, eye.y, eye.z, 0.0f};
    h.rs.Views().SetCameraData(h.cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), kIdentityCameraRanges);

    ECS::Entity entity = h.world->Create();
    entity.Set(Transform::FromTRS(emitter, Mathematics::Quaternion{}, Vector3{1.0f, 1.0f, 1.0f}));
    ParticleEmitter3D settings{};
    settings.Stack.Set(stack);
    entity.Set(settings);
    ParticleRenderer renderer{};
    renderer.ThinningStart = 9.99f;
    renderer.ThinningEnd = 9.995f;
    entity.Set(renderer);
    for (int frame = 0; frame < 4; ++frame)
        StepWithSimulation(h, simulation);
    // The particle is drawn and its light submitted once its material has a pipeline.
    StandInParticlePipelines(h);
    StepWithSimulation(h, simulation);
    EXPECT_EQ(h.Stats().LiveParticles, 1u) << "positive control: the particle must be alive";
    result.Drawn = h.rs.HasUnversionedMotion(h.viewId);
    for (const auto& light : h.rs.GetWorldLights(h.worldId))
        result.Lights.push_back(light.positionWS);
    return result;
}
} // namespace

namespace
{
// Where the processor "test.untilTheMeshPart" waits until the extraction forks its renderables on the pool.
struct MeshPartGate
{
    std::atomic<const JobSystem::WorkStealingThreadPool*> Pool{nullptr};
    // The jobs that the pool had received when the simulation had started: 0 until then.
    std::atomic<uint64> PublishedAtTheStart{0};
    std::atomic<bool> SawTheMeshPart{false};
};
MeshPartGate g_MeshPartGate;

void WaitForTheMeshPart(Particles::ParticleProcessorContext&)
{
    // Ends the wait of a test that fails.
    constexpr std::chrono::seconds kLongestWait{10};
    const auto* pool = g_MeshPartGate.Pool.load();
    if (!pool)
        return;
    const auto forked = [pool]
    {
        const uint64 published = g_MeshPartGate.PublishedAtTheStart.load();
        return published != 0u && pool->GetPublishedJobCount() > published;
    };
    const auto deadline = std::chrono::steady_clock::now() + kLongestWait;
    while (!forked() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    g_MeshPartGate.SawTheMeshPart.store(forked());
}
} // namespace

// The extraction does its mesh part before it joins the particle simulation: the emitter goes on only when the
// extraction has forked its renderables, and its particles still reach the extraction of the same frame.
TEST_F(ExtractionFastPathTest, TheMeshPartRunsBesideTheParticleSimulation)
{
    auto processor = Particles::ParticleDragProcessor();
    processor.Id = "test.untilTheMeshPart";
    processor.Execute = WaitForTheMeshPart;
    ASSERT_TRUE(Particles::ParticleProcessorRegistry::Register(processor));
    AssetManager assets;
    const GUID stack = GUID::Generate();
    auto asset = std::make_shared<Particles::ParticleStackAsset>(stack, "gate.particlestack");
    const std::string json =
        R"({"version":1,"entryPhase":1,"lifetime":100,"phases":[{"id":1,"label":"Spawn","processors":[)"
        R"({"type":"emitBurst","id":2,"stage":"emission","parameters":{"count":256}},)"
        R"({"type":"test.untilTheMeshPart","id":3,"stage":"update"}]}]})";
    ASSERT_TRUE(asset->LoadFromData(std::vector<uint8>(json.begin(), json.end())));
    assets.RegisterLoadedAsset(stack, asset);

    JobSystem::WorkStealingThreadPool pool(3);
    auto particles = std::make_shared<Particles::ParticleWorldState>();
    particles->Assets = &assets;
    Particles::ParticleSimulationSystem simulation(particles, Particles::ParticleUpdateEnd::AtFirstReader);
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true, &pool));
    h.extraction = std::make_unique<RenderExtractionSystem>(&h.rs, particles);
    ECS::Entity emitter = h.world->Create();
    emitter.Set(MakeTransformAt(0.0f, 0.0f, 0.5f));
    ParticleEmitter3D settings{};
    settings.Stack.Set(stack);
    settings.Amount = 256;
    settings.TicksPerSecond = 0; // a tick in each frame
    emitter.Set(settings);
    StepWithSimulation(h, simulation);
    StepWithSimulation(h, simulation);
    ASSERT_EQ(h.Stats().LiveParticles, 256u);

    // Enough renderables for a fork of the mesh part.
    for (int index = 0; index < 2500; ++index)
        h.SpawnRenderable(0.0f, 0.0f, 0.5f);
    h.rs.BeginWorldDrawFrame();
    h.hierarchy.Update(*h.world, kDt);
    g_MeshPartGate.Pool.store(&pool);
    simulation.Update(*h.world, kDt);
    g_MeshPartGate.PublishedAtTheStart.store(pool.GetPublishedJobCount());
    h.extraction->Update(*h.world, kDt);
    g_MeshPartGate.Pool.store(nullptr);

    EXPECT_TRUE(g_MeshPartGate.SawTheMeshPart.load()) << "the extraction joined the simulation before its mesh part";
    EXPECT_FALSE(particles->IsUpdatePending());
    EXPECT_EQ(h.Stats().LiveParticles, 256u);
    EXPECT_EQ(h.Stats().ParticleEmitterCount, 1u);
}

// One still particle 9.9845 m in front of the camera, near the origin and 300 km out. 300 km out its
// z = 299,525.9845 m rounds to 299,526 m in 32 bits, 10 m from the camera, past the thinning end, and
// the camera is in the sector before the particle's (the edge is at z = 299,520 m). The view culls and
// thins the particle by its exact position, and its light is at that position.
TEST_F(ExtractionFastPathTest, AParticle300KilometersOutIsDrawnThinnedAndLitAtItsExactPosition)
{
    const StillParticleView nearView =
        ViewOneStillParticle(m_Device, Mathematics::WorldPosition{0.0, 2.0, -0.0155}, Vector3{0.0f, 2.0f, -10.0f});
    const StillParticleView farView = ViewOneStillParticle(m_Device, Mathematics::WorldPosition{300000.0, 2.0, 299525.9845},
                                                           Vector3{300000.0f, 2.0f, 299516.0f});

    EXPECT_TRUE(nearView.Drawn) << "near the origin the particle is inside the thinning start";
    EXPECT_TRUE(farView.Drawn) << "300 km out the particle is as far from the camera as near the origin";
    ASSERT_EQ(nearView.Lights.size(), 1u);
    ASSERT_EQ(farView.Lights.size(), 1u);
    EXPECT_NEAR(nearView.Lights[0].X, 0.0, 1.0e-3);
    EXPECT_NEAR(nearView.Lights[0].Y, 2.0, 1.0e-3);
    EXPECT_NEAR(nearView.Lights[0].Z, -0.0155, 1.0e-3);
    EXPECT_NEAR(farView.Lights[0].X, 300000.0, 1.0e-3);
    EXPECT_NEAR(farView.Lights[0].Y, 2.0, 1.0e-3);
    EXPECT_NEAR(farView.Lights[0].Z, 299525.9845, 1.0e-3);
}

// Emitters whose renderers match draw with one shared material, so their particles, sorted together
// by depth, merge into one run: one draw for both emitters.
TEST_F(ExtractionFastPathTest, EmittersSharingAMaterialDrawInOneRun)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    for (uint32 index = 0; index < 2; ++index)
    {
        ECS::Entity emitter = h.world->Create();
        emitter.Set(MakeTransformAt(0.0f, -0.9f, 0.5f));
        ParticleEmitter3D settings{};
        settings.Seed = 11u + index;
        emitter.Set(settings);
        emitter.Set(ParticleRenderer{});
    }
    h.world->ProcessCommands();
    for (int frame = 0; frame < 60; ++frame)
        h.StepFrame();
    ASSERT_EQ(h.Stats().ParticleEmitterCount, 2u);
    ASSERT_GT(h.Stats().LiveParticles, 8u);
    uint32 materialIndex = 1;
    h.rs.Materials().Registry().ForEachMutable(
        [&materialIndex](const GUID&, Material& material)
        {
            if (material.GetGraphicsPipelineId().IsValid())
                return;
            Material::TestFactory::SetGraphicsPipelineId(material, Rendering::GraphicsPipelineId{1u});
            Material::TestFactory::SetGpuSceneMaterialIndex(material, materialIndex++);
        });
    ASSERT_EQ(materialIndex, 2u) << "positive control: matching renderers share one material";
    h.StepFrame();
    h.rs.EmitProducerForwardCommandsForView(h.viewId);
    const auto commands = h.rs.GetLateForwardCommands(h.viewId);
    ASSERT_FALSE(commands.empty()) << "positive control: the particles must reach the view";
    EXPECT_EQ(commands.size(), 1u) << "particles of one material must merge into one draw across emitters";
}

// A Lit particle whose Particle Sheet is still loading submits no draw: the sheet's cells and light would change
// under it. Once the sheet loads, the particle draws. The one worker of the asset manager's pool is held, so the
// load stays queued while the frames run.
TEST_F(ExtractionFastPathTest, AParticleWhoseSheetIsLoadingDrawsOnlyOnceItLoads)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("ge-sheet-loading-" + GUID::Generate().ToString());
    fs::create_directories(root);
    {
        std::ofstream sheetFile(root / "Smoke.particlesheet", std::ios::binary);
        sheetFile << R"({"source":"Imported","contrast":1,"imported":{"lightMapA":")" << GUID::Generate().ToString()
                  << R"(","lightMapB":")" << GUID::Generate().ToString()
                  << R"(","packing":"SignedAxes","columns":1,"rows":1,"frameCount":0}})";
    }
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue(pool);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    AssetSourceDesc project;
    project.Alias = std::string(kAssetSourceAliasProject);
    project.Root = root;
    project.RequiresScan = false;
    project.RegisterFileWatcher = false;
    ASSERT_TRUE(assets.RegisterSource(project));
    const GUID sheet = assets.ResolveAssetGuid("Smoke.particlesheet");
    ASSERT_FALSE(sheet.IsNull());
    const GUID stack = GUID::Generate();
    auto stackAsset = std::make_shared<Particles::ParticleStackAsset>(stack, "still.particlestack");
    const std::vector<uint8> bytes(kStillLitParticleStack.begin(), kStillLitParticleStack.end());
    ASSERT_TRUE(stackAsset->LoadFromData(bytes));
    assets.RegisterLoadedAsset(stack, stackAsset);
    auto particles = std::make_shared<Particles::ParticleWorldState>();
    particles->Assets = &assets;
    Particles::ParticleSimulationSystem simulation(particles);

    std::promise<void> release;
    std::atomic<bool> held = false;
    pool.Submit([gate = release.get_future().share(), &held]
                {
                    held.store(true);
                    gate.wait();
                });
    while (!held.load())
        std::this_thread::yield();

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.extraction = std::make_unique<RenderExtractionSystem>(&h.rs, particles);
    CameraData camera{};
    camera.view = Mathematics::MakeTranslation(Vector3{0.0f, 0.0f, 10.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    camera.cameraPos = {0.0f, 0.0f, -10.0f, 0.0f};
    h.rs.Views().SetCameraData(h.cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), kIdentityCameraRanges);
    ECS::Entity entity = h.world->Create();
    entity.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    ParticleEmitter3D settings{};
    settings.Stack.Set(stack);
    entity.Set(settings);
    ParticleRenderer renderer{};
    renderer.Lighting = ParticleLightingMode::Lit;
    renderer.Sheet.Set(sheet);
    entity.Set(renderer);
    for (int frame = 0; frame < 4; ++frame)
    {
        StepWithSimulation(h, simulation);
        StandInParticlePipelines(h);
    }
    StepWithSimulation(h, simulation);
    EXPECT_EQ(h.Stats().LiveParticles, 1u) << "positive control: the particle must be alive";
    EXPECT_EQ(assets.GetAsset(sheet), nullptr) << "the sheet must still be loading";
    EXPECT_FALSE(h.rs.HasUnversionedMotion(h.viewId)) << "a particle whose sheet is loading must not draw";

    release.set_value();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!assets.GetAsset(sheet) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_NE(assets.GetAsset(sheet), nullptr) << "the sheet did not load";
    for (int frame = 0; frame < 2; ++frame)
    {
        StepWithSimulation(h, simulation);
        StandInParticlePipelines(h);
    }
    StepWithSimulation(h, simulation);
    EXPECT_TRUE(h.rs.HasUnversionedMotion(h.viewId)) << "the particle must draw once its sheet is loaded";
    std::error_code ec;
    fs::remove_all(root, ec);
}

namespace
{
std::string StillParticleSheetText(std::string_view packing)
{
    return std::string(R"({"source":"Imported","contrast":1,"imported":{)") +
           R"("lightMapA":"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee","lightMapB":"aaaaaaaa-bbbb-cccc-dddd-ffffffffffff",)" +
           R"("packing":")" + std::string(packing) +
           R"(","columns":1,"rows":1,"frameCount":0}})";
}

// How many registered materials carry the keywords that a Lit renderer with `sheet` asks for.
size_t MaterialsForSheet(const ExtractionHarness& h, const ParticleRenderer& renderer,
                         const Particles::ParticleSheet& sheet)
{
    const MaterialDocument doc = Particles::BuildParticleRenderMaterialDocument(renderer, &sheet, nullptr);
    std::vector<uint64_t> ids;
    for (const std::string& keyword : doc.keywords)
        ids.push_back(static_cast<uint64_t>(HashStringId(keyword)));
    const uint64_t keywords = Rendering::CombineUserKeywordHash(std::move(ids));
    size_t count = 0;
    h.rs.Materials().Registry().ForEach([keywords, &count](const GUID&, const Material& material)
                                        { count += material.GetVariantKey().userKeywordHash == keywords ? 1u : 0u; });
    return count;
}
} // namespace

// A sheet edited while a Lit particle draws with it reaches the particle's material: a reload of the sheet with
// another packing rebuilds the material with that packing's keywords.
TEST_F(ExtractionFastPathTest, AnEditedSheetRebuildsTheMaterialOfAParticleThatDrawsWithIt)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("ge-sheet-edit-" + GUID::Generate().ToString());
    fs::create_directories(root);
    std::ofstream(root / "Smoke.particlesheet", std::ios::binary) << StillParticleSheetText("SignedAxes");
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue(pool);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    AssetSourceDesc project;
    project.Alias = std::string(kAssetSourceAliasProject);
    project.Root = root;
    project.RequiresScan = false;
    project.RegisterFileWatcher = false;
    ASSERT_TRUE(assets.RegisterSource(project));
    const GUID sheet = assets.ResolveAssetGuid("Smoke.particlesheet");
    ASSERT_FALSE(sheet.IsNull());
    const GUID stack = GUID::Generate();
    auto stackAsset = std::make_shared<Particles::ParticleStackAsset>(stack, "still.particlestack");
    const std::vector<uint8> bytes(kStillLitParticleStack.begin(), kStillLitParticleStack.end());
    ASSERT_TRUE(stackAsset->LoadFromData(bytes));
    assets.RegisterLoadedAsset(stack, stackAsset);
    auto particles = std::make_shared<Particles::ParticleWorldState>();
    particles->Assets = &assets;
    Particles::ParticleSimulationSystem simulation(particles);

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.extraction = std::make_unique<RenderExtractionSystem>(&h.rs, particles);
    ECS::Entity entity = h.world->Create();
    entity.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    ParticleEmitter3D settings{};
    settings.Stack.Set(stack);
    entity.Set(settings);
    ParticleRenderer renderer{};
    renderer.Lighting = ParticleLightingMode::Lit;
    renderer.Sheet.Set(sheet);
    entity.Set(renderer);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!assets.GetAsset(sheet) && std::chrono::steady_clock::now() < deadline)
    {
        StepWithSimulation(h, simulation);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto asset = std::dynamic_pointer_cast<Particles::ParticleSheetAsset>(assets.GetAsset(sheet));
    ASSERT_NE(asset, nullptr) << "the sheet did not load";
    StepWithSimulation(h, simulation);
    ASSERT_EQ(MaterialsForSheet(h, renderer, asset->Resolve(assets)), 1u)
        << "positive control: the particle draws with the sheet's packing";

    std::ofstream(root / "Smoke.particlesheet", std::ios::binary | std::ios::trunc)
        << StillParticleSheetText("RightTopBackRgba");
    ASSERT_EQ(asset->Reload(), ReloadOutcome::Reloaded);
    StepWithSimulation(h, simulation);
    const Particles::ParticleSheet edited = asset->Resolve(assets);
    ASSERT_EQ(edited.Packing, Particles::ParticleSheetPacking::RightTopBackRgba);
    EXPECT_EQ(MaterialsForSheet(h, renderer, edited), 1u) << "the particle's material did not take the edited sheet";
    std::error_code ec;
    fs::remove_all(root, ec);
}

namespace
{
// Whether the view's late forward draws use a material with the keywords that a Lit renderer with `sheet` asks for.
bool DrawsWithSheet(ExtractionHarness& h, const ParticleRenderer& renderer, const Particles::ParticleSheet* sheet)
{
    const MaterialDocument doc = Particles::BuildParticleRenderMaterialDocument(renderer, sheet, nullptr);
    std::vector<uint64_t> ids;
    for (const std::string& keyword : doc.keywords)
        ids.push_back(static_cast<uint64_t>(HashStringId(keyword)));
    const uint64_t keywords = Rendering::CombineUserKeywordHash(std::move(ids));
    h.rs.EmitProducerForwardCommandsForView(h.viewId);
    for (const DrawCommand& command : h.rs.GetLateForwardCommands(h.viewId))
        if (command.Material && command.Material->GetVariantKey().userKeywordHash == keywords)
            return true;
    return false;
}

// Two frames: the first registers a switched material, the second draws it with the stand-in pipeline.
void StepToTheNextDraw(ExtractionHarness& h, Particles::ParticleSimulationSystem& simulation)
{
    StepWithSimulation(h, simulation);
    StandInParticlePipelines(h);
    StepWithSimulation(h, simulation);
}
} // namespace

// A renderer switched between two loaded sheets draws the sheet it names at the next frame, the way back too, and a
// renderer whose sheet is cleared draws as Lit with no sheet.
TEST_F(ExtractionFastPathTest, ASwitchBetweenLoadedSheetsDrawsTheNewSheetAtOnce)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("ge-sheet-switch-" + GUID::Generate().ToString());
    fs::create_directories(root);
    std::ofstream(root / "A.particlesheet", std::ios::binary) << StillParticleSheetText("SignedAxes");
    std::ofstream(root / "B.particlesheet", std::ios::binary) << StillParticleSheetText("RightTopBackRgba");
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue(pool);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    AssetSourceDesc project;
    project.Alias = std::string(kAssetSourceAliasProject);
    project.Root = root;
    project.RequiresScan = false;
    project.RegisterFileWatcher = false;
    ASSERT_TRUE(assets.RegisterSource(project));
    const GUID sheetA = assets.ResolveAssetGuid("A.particlesheet");
    const GUID sheetB = assets.ResolveAssetGuid("B.particlesheet");
    const GUID stack = GUID::Generate();
    auto stackAsset = std::make_shared<Particles::ParticleStackAsset>(stack, "still.particlestack");
    const std::vector<uint8> bytes(kStillLitParticleStack.begin(), kStillLitParticleStack.end());
    ASSERT_TRUE(stackAsset->LoadFromData(bytes));
    assets.RegisterLoadedAsset(stack, stackAsset);
    auto particles = std::make_shared<Particles::ParticleWorldState>();
    particles->Assets = &assets;
    Particles::ParticleSimulationSystem simulation(particles);

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.extraction = std::make_unique<RenderExtractionSystem>(&h.rs, particles);
    CameraData camera{};
    camera.view = Mathematics::MakeTranslation(Vector3{0.0f, 0.0f, 10.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    camera.cameraPos = {0.0f, 0.0f, -10.0f, 0.0f};
    h.rs.Views().SetCameraData(h.cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), kIdentityCameraRanges);
    ECS::Entity entity = h.world->Create();
    entity.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    ParticleEmitter3D settings{};
    settings.Stack.Set(stack);
    entity.Set(settings);
    ParticleRenderer renderer{};
    renderer.Lighting = ParticleLightingMode::Lit;
    renderer.Sheet.Set(sheetA);
    entity.Set(renderer);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while ((!assets.GetAsset(sheetA) || !assets.GetAsset(sheetB)) && std::chrono::steady_clock::now() < deadline)
    {
        assets.GetAssetOrRequestLoad(sheetB);
        StepWithSimulation(h, simulation);
        StandInParticlePipelines(h);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto assetA = std::dynamic_pointer_cast<Particles::ParticleSheetAsset>(assets.GetAsset(sheetA));
    const auto assetB = std::dynamic_pointer_cast<Particles::ParticleSheetAsset>(assets.GetAsset(sheetB));
    ASSERT_NE(assetA, nullptr);
    ASSERT_NE(assetB, nullptr);
    const Particles::ParticleSheet resolvedA = assetA->Resolve(assets);
    const Particles::ParticleSheet resolvedB = assetB->Resolve(assets);
    StepToTheNextDraw(h, simulation);
    ASSERT_TRUE(DrawsWithSheet(h, renderer, &resolvedA)) << "positive control: the particle draws with sheet A";

    renderer.Sheet.Set(sheetB);
    entity.Set(renderer);
    StepToTheNextDraw(h, simulation);
    EXPECT_TRUE(DrawsWithSheet(h, renderer, &resolvedB)) << "the particle still draws sheet A after the switch to B";
    EXPECT_FALSE(DrawsWithSheet(h, renderer, &resolvedA));

    renderer.Sheet.Set(sheetA);
    entity.Set(renderer);
    StepToTheNextDraw(h, simulation);
    EXPECT_TRUE(DrawsWithSheet(h, renderer, &resolvedA)) << "the particle still draws sheet B after the switch back";

    renderer.Sheet.Set(GUID::Null());
    entity.Set(renderer);
    StepToTheNextDraw(h, simulation);
    EXPECT_TRUE(DrawsWithSheet(h, renderer, nullptr)) << "the particle still draws a sheet after it was cleared";
    std::error_code ec;
    fs::remove_all(root, ec);
}

// Every distinct renderer setting is a distinct particle material, and an emitter walks through many
// of them while a value is dragged in the inspector. A document no emitter draws with any more gives
// its registration back, so the registry does not grow with the edits.
TEST_F(ExtractionFastPathTest, ParticleMaterialEditsReuseTheirRegistration)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity emitter = h.world->Create();
    emitter.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    emitter.Set(ParticleEmitter3D{});
    emitter.Set(ParticleRenderer{});
    h.world->ProcessCommands();
    for (int frame = 0; frame < 30; ++frame)
        h.StepFrame();
    ASSERT_GT(h.Stats().LiveParticles, 0u) << "positive control: the emitter must be drawing";
    const size_t registered = h.rs.Materials().Registry().GetMaterialCount();

    constexpr int kEdits = 20;
    for (int edit = 1; edit <= kEdits; ++edit)
    {
        ParticleRenderer renderer{};
        renderer.EmissionIntensity = static_cast<float>(edit);
        emitter.Set(renderer);
        h.StepFrame();
    }
    EXPECT_EQ(h.Stats().ParticleEmitterCount, 1u);
    EXPECT_LE(h.rs.Materials().Registry().GetMaterialCount(), registered + 1u);
}

// ---------------------------------------------------------------------------
// prevTransform motion-vector contract (TAA P0): while an instance moves, its
// GPUInstance carries {transform = T_f, prevTransform = T_{f-1}}; when it
// stops, the LastPrevDiffers latch forces exactly ONE settle rebuild that
// advances prev := current (else the frozen version gate would leave a
// permanent phantom motion vector — the TAA ghost-streak bug), after which
// the instance re-enters Skip and its bytes are stable. Covered on both the
// fast (feed-patch) lane and the full lane.
// ---------------------------------------------------------------------------
namespace
{

// The instance's two matrices, captured for cross-frame comparison.
struct MatrixPair
{
    Mathematics::Matrix4x4 transform;
    Mathematics::Matrix4x4 prev;
};

MatrixPair CaptureMatrices(const ExtractionHarness& h, uint32 slot)
{
    const auto& inst = h.rs.GetGPUScene()->GetInstances()[slot];
    return MatrixPair{inst.transform, inst.prevTransform};
}

// A byte compare: a change of the sign of a zero is a difference.
bool SameMatrix(const Mathematics::Matrix4x4& a, const Mathematics::Matrix4x4& b)
{
    return std::memcmp(a.Data(), b.Data(), sizeof(float) * 16) == 0;
}

} // namespace

TEST_F(ExtractionFastPathTest, PrevTransformLagsWhileMovingAndSettlesOnStop)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    h.SpawnRenderable(3.0f, 0.0f, 0.0f); // a static neighbor that must stay quiescent
    ASSERT_TRUE(h.PrimeToFastPath());

    auto* mg = h.world->GetComponent<MeshGPUData>(mover.GetHandle());
    ASSERT_NE(mg, nullptr);
    const uint32 slot = mg->instanceIndex;
    ASSERT_NE(slot, 0xFFFFFFFFu);

    // Spawn frames: prev == transform (no history).
    const MatrixPair rest = CaptureMatrices(h, slot);
    EXPECT_TRUE(SameMatrix(rest.prev, rest.transform));

    // Move for three frames: prev must lag transform by exactly one frame.
    MatrixPair before = rest;
    for (int f = 0; f < 3; ++f)
    {
        mover.Set(MakeTransformAt(0.0f, 1.0f + static_cast<float>(f), 0.0f));
        h.StepFrame();
        const MatrixPair now = CaptureMatrices(h, slot);
        EXPECT_FALSE(SameMatrix(now.transform, before.transform)) << "frame " << f;
        EXPECT_TRUE(SameMatrix(now.prev, before.transform))
            << "prevTransform must equal LAST frame's transform (frame " << f << ")";
        const auto* mgNow = h.world->GetComponent<MeshGPUData>(mover.GetHandle());
        ASSERT_NE(mgNow, nullptr);
        EXPECT_TRUE(mgNow->LastPrevDiffers) << "latch must be set while moving";
        before = now;
    }

    // Stop. The dirty feed re-delivers the last write for one more window;
    // that re-delivery is the settle rebuild: prev := current, latch clears.
    h.StepFrame();
    const MatrixPair settled = CaptureMatrices(h, slot);
    EXPECT_TRUE(SameMatrix(settled.transform, before.transform));
    EXPECT_TRUE(SameMatrix(settled.prev, settled.transform))
        << "one frame after the stop, prevTransform must have advanced to current";
    {
        const auto* mgNow = h.world->GetComponent<MeshGPUData>(mover.GetHandle());
        ASSERT_NE(mgNow, nullptr);
        EXPECT_FALSE(mgNow->LastPrevDiffers);
    }

    // Quiescence: the following frame patches nothing and the bytes hold.
    h.StepFrame();
    EXPECT_NE(h.Stats().FastFrame, 0u);
    EXPECT_EQ(h.Stats().FeedPatchedCount, 0u)
        << "a settled mover must not keep re-patching";
    const MatrixPair after = CaptureMatrices(h, slot);
    EXPECT_TRUE(SameMatrix(after.transform, settled.transform));
    EXPECT_TRUE(SameMatrix(after.prev, settled.prev));
}

TEST_F(ExtractionFastPathTest, PrevTransformSettlesOnFullLaneToo)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, false)); // full lane every frame
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    h.StepFrame();
    h.StepFrame();

    auto* mg = h.world->GetComponent<MeshGPUData>(mover.GetHandle());
    ASSERT_NE(mg, nullptr);
    const uint32 slot = mg->instanceIndex;
    ASSERT_NE(slot, 0xFFFFFFFFu);

    MatrixPair before = CaptureMatrices(h, slot);
    mover.Set(MakeTransformAt(0.0f, 5.0f, 0.0f));
    h.StepFrame();
    const MatrixPair moved = CaptureMatrices(h, slot);
    EXPECT_TRUE(SameMatrix(moved.prev, before.transform));
    EXPECT_FALSE(SameMatrix(moved.prev, moved.transform));

    // Stop: the full lane's LastPrevDiffers gate forces one settle rebuild.
    h.StepFrame();
    const MatrixPair settled = CaptureMatrices(h, slot);
    EXPECT_TRUE(SameMatrix(settled.prev, settled.transform));
    EXPECT_TRUE(SameMatrix(settled.transform, moved.transform));

    // And exactly one: the next frame skips (no rebuild for this instance).
    const uint32 rebuildsBefore = h.Stats().RebuildCount;
    h.StepFrame();
    EXPECT_EQ(h.Stats().RebuildCount, 0u)
        << "post-settle frame must skip every instance (had " << rebuildsBefore
        << " rebuilds on the settle frame)";
    const MatrixPair after = CaptureMatrices(h, slot);
    EXPECT_TRUE(SameMatrix(after.prev, settled.prev));
    EXPECT_TRUE(SameMatrix(after.transform, settled.transform));
}

namespace
{

// The exact world position of a matrix's translation drawn in the instance's packed sector:
// sector * kWorldSectorSize + translation, in double.
Mathematics::WorldPosition InstanceWorldPosition(const GPUInstance& inst, const float* matrix)
{
    int32 sx = 0, sy = 0, sz = 0;
    UnpackSector(inst.sectorPacked[0], inst.sectorPacked[1], sx, sy, sz);
    return Mathematics::WorldPosition::FromSector(Mathematics::Vector3Int{sx, sy, sz},
                                                  Mathematics::Vector3{matrix[12], matrix[13], matrix[14]});
}

void ExpectNearPosition(const Mathematics::WorldPosition& actual, const Mathematics::WorldPosition& expected,
                        double tolerance, const char* what)
{
    EXPECT_NEAR(actual.X, expected.X, tolerance) << what;
    EXPECT_NEAR(actual.Y, expected.Y, tolerance) << what;
    EXPECT_NEAR(actual.Z, expected.Z, tolerance) << what;
}

// Moves one instance across x = 1,536 m (sector 1 to sector 2). On the crossing frame it packs
// sector 2 and its previous matrix, read in sector 2, is where it was. An animated carrier is in
// the always-refresh subset. Returns whether the move frame took the fast lane.
bool CrossSectorEdgeAndCheck(ExtractionHarness& h, bool primeFastPath, bool animatedCarrier)
{
    constexpr double kTolerance = 1.0e-4;
    const Mathematics::WorldPosition from{1535.9, 3.0, -2.0};
    const Mathematics::WorldPosition to{1536.1, 3.0, -2.0};
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    mover.Set(Transform::FromTRS(from, Mathematics::Quaternion{}, Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
    if (animatedCarrier)
        mover.Set(AnimatorRef{});
    h.world->ProcessCommands();
    if (primeFastPath)
        EXPECT_TRUE(h.PrimeToFastPath());
    else
    {
        h.StepFrame();
        h.StepFrame();
    }
    const auto* mg = h.world->GetComponent<MeshGPUData>(mover.GetHandle());
    EXPECT_NE(mg, nullptr);
    if (mg == nullptr)
        return false;
    const uint32 slot = mg->instanceIndex;

    mover.Set(Transform::FromTRS(to, Mathematics::Quaternion{}, Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
    h.StepFrame();
    const bool fastFrame = h.Stats().FastFrame != 0u;

    const GPUInstance& inst = h.rs.GetGPUScene()->GetInstances()[slot];
    int32 sx = 0, sy = 0, sz = 0;
    UnpackSector(inst.sectorPacked[0], inst.sectorPacked[1], sx, sy, sz);
    EXPECT_EQ(sx, 2) << "x = 1,536.1 m lies in sector 2";
    EXPECT_EQ(sy, 0);
    EXPECT_EQ(sz, 0);
    ExpectNearPosition(InstanceWorldPosition(inst, inst.transform.Data()), to, kTolerance, "current matrix");
    ExpectNearPosition(InstanceWorldPosition(inst, inst.prevTransform.Data()), from, kTolerance,
                       "previous matrix, read in the current sector");
    return fastFrame;
}

} // namespace

// A three-level hierarchy whose root is at 300 km reaches the GPU instance exactly: the packed
// sector times 1,024 m plus the sector-local translation is the double sum within 0.1 mm.
// One float translation has a spacing of 31 mm at 300 km.
TEST_F(ExtractionFastPathTest, HierarchyAt300KmReachesTheGpuInstanceToATenthOfAMillimeter)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const Mathematics::WorldPosition rootPosition{300000.0123, 1200.5, -299000.0071};
    const Mathematics::WorldPosition childPosition{0.1234567, 2.5, 0.0137};
    const Mathematics::WorldPosition grandchildPosition{0.0217, -0.75, 0.4321};
    const Mathematics::Quaternion identity{};
    const Mathematics::Vector3 unitScale{1.0f, 1.0f, 1.0f};

    ECS::Entity root = h.world->Create(Transform::FromTRS(rootPosition, identity, unitScale));
    ECS::Entity child = h.world->Create(Transform::FromTRS(childPosition, identity, unitScale));
    child.Set(Parent{root.GetHandle()});
    ECS::Entity grandchild = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    grandchild.Set(Transform::FromTRS(grandchildPosition, identity, unitScale));
    grandchild.Set(Parent{child.GetHandle()});
    h.StepFrame();
    h.StepFrame();

    const auto* mg = h.world->GetComponent<MeshGPUData>(grandchild.GetHandle());
    ASSERT_NE(mg, nullptr);
    ASSERT_NE(mg->instanceIndex, 0xFFFFFFFFu);
    const GPUInstance& inst = h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex];
    const Mathematics::WorldPosition expected{rootPosition.X + childPosition.X + grandchildPosition.X,
                                              rootPosition.Y + childPosition.Y + grandchildPosition.Y,
                                              rootPosition.Z + childPosition.Z + grandchildPosition.Z};
    ExpectNearPosition(InstanceWorldPosition(inst, inst.transform.Data()), expected, 1.0e-4, "grandchild");
}

// The bounding center at 300 km is in the instance's packed sector: the sector times 1,024 m
// plus the stored center is the exact center within 0.1 mm. A full-world float center has a
// spacing of 31 mm at 300 km.
TEST_F(ExtractionFastPathTest, BoundingCenterAt300KmIsSectorLocalAndExact)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const Mathematics::WorldPosition position{300000.0123, 1200.5, -299000.0071};
    const Mathematics::Vector3 localCenter{0.25f, 0.5f, -0.125f};
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    e.Set(Transform::FromTRS(position, Mathematics::Quaternion{}, Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
    LocalBounds lb{};
    lb.Box.center = localCenter;
    lb.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    e.Set(lb);
    h.StepFrame();
    h.StepFrame();

    const auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    ASSERT_NE(mg, nullptr);
    ASSERT_NE(mg->instanceIndex, 0xFFFFFFFFu);
    const GPUInstance& inst = h.rs.GetGPUScene()->GetInstances()[mg->instanceIndex];
    int32 sx = 0, sy = 0, sz = 0;
    UnpackSector(inst.sectorPacked[0], inst.sectorPacked[1], sx, sy, sz);
    const Mathematics::WorldPosition center =
        Mathematics::WorldPosition::FromSector(Mathematics::Vector3Int{sx, sy, sz}, inst.boundingCenter);
    const Mathematics::WorldPosition expected{position.X + localCenter.x, position.Y + localCenter.y,
                                              position.Z + localCenter.z};
    ExpectNearPosition(center, expected, 1.0e-4, "bounding center");
}

TEST_F(ExtractionFastPathTest, SectorEdgeCrossingKeepsTheMotionVectorOnThePatchLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    EXPECT_TRUE(CrossSectorEdgeAndCheck(h, true, false)) << "a transform-only move must stay on the patch lane";
}

TEST_F(ExtractionFastPathTest, SectorEdgeCrossingKeepsTheMotionVectorOnTheAlwaysRefreshLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    EXPECT_TRUE(CrossSectorEdgeAndCheck(h, true, true)) << "an animated carrier's move must stay on the fast lane";
}

TEST_F(ExtractionFastPathTest, SectorEdgeCrossingKeepsTheMotionVectorOnTheFullLane)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, false));
    EXPECT_FALSE(CrossSectorEdgeAndCheck(h, false, false));
}

TEST_F(ExtractionFastPathTest, AWorldAppendsRigidAndAnimatedMoversInOrderAndDropsThemWhenTheyStop)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    auto* runtime = SkeletonStore::Instance().GetRuntime(posed.RuntimeId);
    runtime->PrevAtlasPaletteValid = true;
    runtime->PrevAtlasPaletteOffsetBones = 32u;
    ECS::Entity rigid = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity moving = SpawnAnimatedPart(h, 2.0f, posed.SkeletonId, posed.RuntimeId);
    const ECS::Entity kept = SpawnAnimatedPart(h, 4.0f, posed.SkeletonId, posed.RuntimeId);
    ASSERT_TRUE(h.PrimeToFastPath());
    h.StepFrame();

    h.rs.BeginWorldDrawFrame();
    const RenderServices::FrameMoverRecord earlierWorld[] = {{12345u, h.meshHandle, 0u, 0u}};
    h.rs.AddFrameMovers(earlierWorld);
    rigid.Set(MakeTransformAt(0.0f, 1.0f, 0.0f));
    moving.Set(MakeTransformAt(2.0f, 1.0f, 0.0f));
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    ASSERT_EQ(h.Stats().SubsetReadCount, 1u);
    const auto movers = h.rs.GetFrameMovers();
    ASSERT_EQ(movers.size(), 4u);
    EXPECT_EQ(movers[0].InstanceIndex, 12345u);
    EXPECT_EQ(movers[1].InstanceIndex, h.world->GetComponent<MeshGPUData>(rigid.GetHandle())->instanceIndex);
    EXPECT_EQ(movers[2].InstanceIndex, h.world->GetComponent<MeshGPUData>(moving.GetHandle())->instanceIndex);
    EXPECT_EQ(movers[3].InstanceIndex, h.world->GetComponent<MeshGPUData>(kept.GetHandle())->instanceIndex);
    for (size_t i = 2; i < movers.size(); ++i)
    {
        EXPECT_EQ(movers[i].SkinPaletteOffset, 64u);
        EXPECT_EQ(movers[i].PrevSkinPaletteOffset, 32u);
    }

    h.rs.BeginWorldDrawFrame();
    h.world->GetComponentForWrite<AnimatorRef>(moving.GetHandle())->ClipIndex = 0;
    h.world->GetComponentForWrite<AnimatorRef>(kept.GetHandle())->ClipIndex = 0;
    h.StepFrame();
    EXPECT_TRUE(h.rs.GetFrameMovers().empty());
}

// The skinning dispatch of the last frame can leave a rig's range out. That range holds no previous pose, so the rig's
// movers carry none. After a frame that wrote the range, they carry its offset.
TEST_F(ExtractionFastPathTest, AMoverCarriesNoPreviousPaletteThatTheLastDispatchLeftOut)
{
    constexpr uint32 kPreviousOffset = 32u;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const PosedRuntime posed = MakePosedRuntime(64u);
    auto* runtime = SkeletonStore::Instance().GetRuntime(posed.RuntimeId);
    runtime->PrevAtlasPaletteValid = true;
    runtime->PrevAtlasPaletteOffsetBones = kPreviousOffset;
    ECS::Entity moving = SpawnAnimatedPart(h, 2.0f, posed.SkeletonId, posed.RuntimeId);
    SpawnAnimatedPart(h, 4.0f, posed.SkeletonId, posed.RuntimeId);
    ASSERT_TRUE(h.PrimeToFastPath());

    GPUAnimationDataStore& store = h.rs.GetGPUAnimationDataStore();
    GPUAnimInstance record{};
    record.atlasOutputOffset = kPreviousOffset;
    uint32 frame = 0;
    const auto expectPrevious = [&](uint32 expected, const char* when)
    {
        store.BeginFrame(++frame);
        h.rs.BeginWorldDrawFrame();
        moving.Set(MakeTransformAt(2.0f, static_cast<float>(frame), 0.0f));
        h.StepFrame();
        ASSERT_EQ(h.Stats().FastFrame, 1u) << when;
        const auto movers = h.rs.GetFrameMovers();
        ASSERT_EQ(movers.size(), 2u) << when;
        for (const RenderServices::FrameMoverRecord& mover : movers)
            EXPECT_EQ(mover.PrevSkinPaletteOffset, expected) << when;
    };

    // No cull slice is submitted, so the choice leaves the record out.
    store.BeginFrame(++frame);
    store.AddInstance(record);
    store.GetPoseChoice().KeepPosesOfCulledRows(store.GetInstances(), *h.rs.GetGPUScene(), *h.rs.GetGPUCullingPipeline());
    ASSERT_TRUE(store.GetPoseChoice().IsSkippedThisFrame(kPreviousOffset));
    expectPrevious(RenderServices::kNoPreviousSkinPalette, "after a frame that left the range out");

    // This frame makes no choice, so its dispatch writes the record.
    store.AddInstance(record);
    ASSERT_FALSE(store.GetPoseChoice().IsSkippedThisFrame(kPreviousOffset));
    expectPrevious(kPreviousOffset, "after a frame that wrote the range");
}

TEST_F(ExtractionFastPathTest, FrameMoversListCarriesMoversNotSettles)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    auto* mg = h.world->GetComponent<MeshGPUData>(mover.GetHandle());
    ASSERT_NE(mg, nullptr);
    const uint32 slot = mg->instanceIndex;

    // The harness never calls BeginWorldDrawFrame (which clears the list), so
    // assert on the per-step DELTA of the accumulating list.
    const size_t countBefore = h.rs.GetFrameMovers().size();
    mover.Set(MakeTransformAt(0.0f, 9.0f, 0.0f));
    h.StepFrame();
    const auto moversAfterMove = h.rs.GetFrameMovers();
    ASSERT_GT(moversAfterMove.size(), countBefore) << "a moving instance must be listed";
    bool found = false;
    for (size_t i = countBefore; i < moversAfterMove.size(); ++i)
        found = found || (moversAfterMove[i].InstanceIndex == slot &&
                          static_cast<uint64>(moversAfterMove[i].MeshHandle) ==
                              static_cast<uint64>(h.meshHandle));
    EXPECT_TRUE(found);

    // The settle frame writes prev := current (zero object MV) — not a mover.
    const size_t countAfterMove = moversAfterMove.size();
    h.StepFrame();
    EXPECT_EQ(h.rs.GetFrameMovers().size(), countAfterMove)
        << "the settle rebuild must not enter the movers list";
}

// A skinned mover's previous palette offset must tell "no pose last frame" from "same offset as last frame": a
// runtime keeps its atlas range while it publishes, so Previous == Current is the steady case. On a spawn frame
// Previous := Current would point the motion-vector stage at last frame's atlas, at a range another runtime held.
TEST_F(ExtractionFastPathTest, SkinnedMoverCarriesNoPreviousPaletteSentinelOnSpawnFrame)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    auto& skStore = SkeletonStore::Instance();
    const uint32 skeletonId = skStore.CreateSkeleton(1);
    ASSERT_NE(skeletonId, 0u);
    if (auto* skel = skStore.Get(skeletonId))
    {
        skel->Parent = {-1};
        skel->InverseBind.resize(16);
        SetIdentityMatrix(skel->InverseBind.data());
        skel->BindPose.resize(16);
        SetIdentityMatrix(skel->BindPose.data());
        skel->RestTranslation = {0.0f, 0.0f, 0.0f};
        skel->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f};
        skel->RestScale = {1.0f, 1.0f, 1.0f};
        skel->SkinJointCount = 1;
        skel->JointNodes = {0};
    }
    const uint32 runtimeId = skStore.CreateRuntime(skeletonId);
    ASSERT_NE(runtimeId, 0u);
    auto* runtime = skStore.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    runtime->CompactSkinMatrices.Write().resize(12, 0.0f);

    ECS::Entity skinned = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    SkinnedMeshRenderer smr{};
    smr.skeletonId = skeletonId;
    skinned.Set(smr);
    SkeletonRef skelRef{};
    skelRef.skeletonId = skeletonId;
    skelRef.runtimeId = runtimeId;
    skinned.Set(skelRef);
    AnimatorRef anim{};
    anim.ClipIndex = 1; // hasActiveAnimation
    skinned.Set(anim);

    // Spawn frame: a palette was published, but RollPaletteOffsets has never
    // aged one into the previous-frame field, so there is no previous pose.
    constexpr uint32 kFirstOffset = 64u;
    runtime->SetAtlasPaletteOffset(kFirstOffset);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());

    auto* mgSkinned = h.world->GetComponent<MeshGPUData>(skinned.GetHandle());
    ASSERT_NE(mgSkinned, nullptr);
    const uint32 slot = mgSkinned->instanceIndex;

    auto findMover = [&](size_t from) -> const RenderServices::FrameMoverRecord* {
        const auto movers = h.rs.GetFrameMovers();
        for (size_t i = movers.size(); i > from; --i)
        {
            if (movers[i - 1].InstanceIndex == slot)
                return &movers[i - 1];
        }
        return nullptr;
    };

    size_t countBefore = h.rs.GetFrameMovers().size();
    runtime->SetAtlasPaletteOffset(kFirstOffset);
    h.StepFrame();
    const RenderServices::FrameMoverRecord* spawnMover = findMover(countBefore);
    ASSERT_NE(spawnMover, nullptr) << "a palette-active instance must be listed as a mover";
    EXPECT_EQ(spawnMover->SkinPaletteOffset, kFirstOffset);
    EXPECT_EQ(spawnMover->PrevSkinPaletteOffset, RenderServices::kNoPreviousSkinPalette)
        << "with no previous pose the consumer must be told to use the CURRENT atlas, "
           "not handed an offset into last frame's ring";

    // Now age the published offset into the previous-frame field and publish a
    // new one: the mover must carry the real previous offset, not the sentinel.
    skStore.RollPaletteOffsets();
    constexpr uint32 kSecondOffset = 128u;
    runtime->SetAtlasPaletteOffset(kSecondOffset);
    countBefore = h.rs.GetFrameMovers().size();
    h.StepFrame();
    const RenderServices::FrameMoverRecord* steadyMover = findMover(countBefore);
    ASSERT_NE(steadyMover, nullptr);
    EXPECT_EQ(steadyMover->SkinPaletteOffset, kSecondOffset);
    EXPECT_EQ(steadyMover->PrevSkinPaletteOffset, kFirstOffset)
        << "a runtime with pose history must pair its current offset with last frame's";

    // A kept offset: the member is posed, not read, and its mover pairs the offset with last frame's.
    skStore.RollPaletteOffsets();
    runtime->SetAtlasPaletteOffset(kSecondOffset);
    countBefore = h.rs.GetFrameMovers().size();
    h.StepFrame();
    ASSERT_EQ(h.Stats().SubsetReadCount, 0u) << "premise: the member is posed, not read";
    const RenderServices::FrameMoverRecord* posedMover = findMover(countBefore);
    ASSERT_NE(posedMover, nullptr);
    EXPECT_EQ(posedMover->SkinPaletteOffset, kSecondOffset);
    EXPECT_EQ(posedMover->PrevSkinPaletteOffset, kSecondOffset) << "a posed member lost its palette history";

    skStore.ReleaseRuntime(runtimeId);
}

// ---------------------------------------------------------------------------
// T18 — continuity, not batch identity. The per-slot continuity stamp is the
// processor-side half of "may a consumer trust state it carried for this
// instance from the previous frame". It must move for events the batch key
// cannot see (a new tenant joining a settled batch, a recycled slot, a mesh
// reloaded behind a stable handle) and must NOT move for the two inputs whose
// history is exact — an idle frame and a transform-only move — or every mover
// would be permanently discontinuous.
// ---------------------------------------------------------------------------
namespace
{

struct BatchKeySnapshot
{
    const Material* material = nullptr;
    uint64 mesh = 0;
    uint32 materialIndex = 0;
    uint32 meshIndex = 0;
    uint32 colorClassId = 0;
    bool operator==(const BatchKeySnapshot&) const = default;
};

// The batch keys WorldDrawBuilder derives from this frame's submissions — the
// identity a key-presence check would have compared. Snapshotted by value so
// two frames can be compared after the builder's span is gone.
std::vector<BatchKeySnapshot> SnapshotBatchKeys(ExtractionHarness& h)
{
    h.rs.BeginWorldDrawFrame();
    h.rs.SubmitWorldSubmissions(h.extraction->GetSubmissionsForTest());
    h.rs.BuildWorldBatchKeys();
    std::vector<BatchKeySnapshot> out;
    for (const auto& key : h.rs.GetEntityBatchKeys(h.viewId))
        out.push_back({key.material, static_cast<uint64>(key.mesh), key.materialIndex,
                       key.meshIndex, key.colorClassId});
    return out;
}

uint32 SlotOf(const ExtractionHarness& h, ECS::Entity e)
{
    const auto* mg = h.world->GetComponent<MeshGPUData>(e.GetHandle());
    return mg ? mg->instanceIndex : 0xFFFFFFFFu;
}

uint32 StampOf(const ExtractionHarness& h, uint32 slot)
{
    return h.rs.GetGPUScene()->GetInstanceContinuityStamp(slot);
}

} // namespace

TEST_F(ExtractionFastPathTest, MorphOnlyBoundsKeepTheirFlagAndHistoryAcrossFullAndFastFrames)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity morph = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    morph.Set(MorphTargetWeights{});
    LocalBounds bounds{};
    bounds.Box.halfExtents = {1.0f, 1.0f, 1.0f};
    morph.Set(bounds);
    ASSERT_TRUE(h.PrimeToFastPath());

    // A missed dirty window forces one full census without changing the mesh.
    h.world->SwapComponentDirtyFeed();
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 0u);
    ASSERT_NE(InstanceFlagsOf(h, morph) & Rendering::kInstanceFlagRigidBounds, 0u);
    const uint32 slot = SlotOf(h, morph);
    ASSERT_NE(slot, 0xFFFFFFFFu);
    const uint32 stamp = StampOf(h, slot);
    ASSERT_NE(stamp, 0u);

    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u);
    EXPECT_EQ(SlotOf(h, morph), slot);
    EXPECT_NE(InstanceFlagsOf(h, morph) & Rendering::kInstanceFlagRigidBounds, 0u);
    EXPECT_EQ(StampOf(h, slot), stamp);
}

TEST_F(ExtractionFastPathTest, ContinuityStampHoldsAcrossIdleAndTransformOnlyFrames)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity mover = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity neighbor = h.SpawnRenderable(3.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());

    const uint32 moverSlot = SlotOf(h, mover);
    const uint32 neighborSlot = SlotOf(h, neighbor);
    ASSERT_NE(moverSlot, 0xFFFFFFFFu);
    const uint32 moverStamp = StampOf(h, moverSlot);
    const uint32 neighborStamp = StampOf(h, neighborSlot);
    EXPECT_NE(moverStamp, 0u);

    // Idle frames on the fast path: no census, no movement.
    for (int f = 0; f < 3; ++f)
    {
        h.StepFrame();
        EXPECT_NE(h.Stats().FastFrame, 0u) << "positive control: the idle path ran";
    }
    EXPECT_EQ(StampOf(h, moverSlot), moverStamp);

    // Transform-only motion is the input prevTransform reproduces exactly; it
    // must never break continuity, on the fast lane or after a settle.
    for (int f = 0; f < 3; ++f)
    {
        mover.Set(MakeTransformAt(0.0f, 1.0f + static_cast<float>(f), 0.0f));
        h.StepFrame();
        EXPECT_EQ(StampOf(h, moverSlot), moverStamp) << "moving frame " << f;
    }
    h.StepFrame(); // settle rebuild (prev := current)
    h.StepFrame();
    EXPECT_EQ(StampOf(h, moverSlot), moverStamp);
    EXPECT_EQ(StampOf(h, neighborSlot), neighborStamp);

    // The same holds when every frame takes the full lane.
    ExtractionHarness full;
    ASSERT_TRUE(full.Initialize(m_Device, false));
    ECS::Entity fullMover = full.SpawnRenderable(0.0f, 0.0f, 0.0f);
    full.StepFrame();
    full.StepFrame();
    const uint32 fullSlot = SlotOf(full, fullMover);
    const uint32 fullStamp = StampOf(full, fullSlot);
    fullMover.Set(MakeTransformAt(0.0f, 5.0f, 0.0f));
    full.StepFrame();
    full.StepFrame();
    EXPECT_EQ(StampOf(full, fullSlot), fullStamp);
}

TEST_F(ExtractionFastPathTest, ContinuityStampMovesForNewAndRecycledTenantsWhileTheBatchKeyHolds)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity anchor = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const std::vector<BatchKeySnapshot> settledKeys = SnapshotBatchKeys(h);
    ASSERT_EQ(settledKeys.size(), 1u);
    const uint32 anchorSlot = SlotOf(h, anchor);
    const uint32 anchorStamp = StampOf(h, anchorSlot);

    // A brand-new instance joins the settled batch: the key set is identical,
    // the newcomer carries its own stamp and the anchor keeps its own.
    ECS::Entity joiner = h.SpawnRenderable(1.0f, 0.0f, 0.0f);
    h.StepFrame();
    EXPECT_EQ(SnapshotBatchKeys(h), settledKeys) << "the newcomer joins the existing key";
    const uint32 joinerSlot = SlotOf(h, joiner);
    ASSERT_NE(joinerSlot, 0xFFFFFFFFu);
    const uint32 joinerStamp = StampOf(h, joinerSlot);
    EXPECT_NE(joinerStamp, 0u);
    EXPECT_EQ(StampOf(h, anchorSlot), anchorStamp);

    // Destroy the joiner and let a new entity recycle its slot: same key set,
    // same slot index, different tenant, different stamp. The harness world
    // deliberately carries no RenderWorldHooks (they reach the scene through
    // EngineCore), so the slot is released here exactly as
    // ReleaseMeshGpuInstance releases it on entity destruction.
    h.rs.GetGPUScene()->RemoveInstance(joinerSlot);
    h.world->DestroyEntity(joiner.GetHandle());
    h.StepFrame();
    ECS::Entity tenant = h.SpawnRenderable(2.0f, 0.0f, 0.0f);
    h.StepFrame();
    ASSERT_EQ(SlotOf(h, tenant), joinerSlot) << "precondition: the freed slot was recycled";
    EXPECT_EQ(SnapshotBatchKeys(h), settledKeys) << "the recycled tenant joins the same key";
    EXPECT_NE(StampOf(h, joinerSlot), joinerStamp);
    EXPECT_EQ(StampOf(h, anchorSlot), anchorStamp);
}

namespace
{

// A one-submesh model whose triangle spans y in [-halfHeight, +halfHeight], so
// two heights hash differently and ReloadModelMeshes re-uploads in place.
std::unique_ptr<ModelAsset> MakeContinuityModel(const GUID& guid, float halfHeight)
{
    Mesh m{};
    m.Name = "ContinuityTriangle";
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = halfHeight;
    v1.Position[0] = -1.0f;
    v1.Position[1] = -halfHeight;
    v2.Position[0] = 1.0f;
    v2.Position[1] = -halfHeight;
    v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
    m.Vertices = {v0, v1, v2};
    m.Indices = {0, 1, 2};
    auto model = std::make_unique<ModelAsset>(guid, std::filesystem::path("Synthetic://Continuity"));
    Vector<Mesh> meshes;
    meshes.push_back(std::move(m));
    model->SetMeshesForTest(std::move(meshes));
    return model;
}

} // namespace

// The production hot-reload path: ReloadModelMeshes re-uploads the changed
// geometry into the SAME handle slot and the SAME GPUScene mesh row, so the
// batch key is identical before and after; only the upload sequence moves.
// The reload notification escalates extraction to the full lane, where the
// upload-sequence compare turns the reload into a rebuild that moves the
// instance's continuity stamp.
TEST_F(ExtractionFastPathTest, ContinuityStampMovesOnAStableHandleMeshReload)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    const GUID modelGuid = FixedGuid(0x77);
    auto model = MakeContinuityModel(modelGuid, 1.0f);
    const auto handles = h.rs.GetMeshGPURegistry().RegisterModelMeshes(modelGuid, *model);
    ASSERT_EQ(handles.size(), 1u);
    ECS::Entity e = h.world->Create();
    e.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(handles[0]);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    e.Set(mr);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());

    const std::vector<BatchKeySnapshot> keysBefore = SnapshotBatchKeys(h);
    ASSERT_EQ(keysBefore.size(), 1u);
    const uint32 slot = SlotOf(h, e);
    ASSERT_NE(slot, 0xFFFFFFFFu);
    const uint32 stampBefore = StampOf(h, slot);
    const auto* entryBefore = h.rs.GetMeshGPURegistry().Find(handles[0]);
    ASSERT_NE(entryBefore, nullptr);
    const uint64 uploadBefore = entryBefore->uploadSeq;
    const uint32 meshRowBefore = entryBefore->gpuMeshIndex;

    auto regrown = MakeContinuityModel(modelGuid, 2.5f);
    const auto report = h.rs.GetMeshGPURegistry().ReloadModelMeshes(modelGuid, *regrown);
    ASSERT_EQ(report.SubmeshesReuploaded, 1u) << "precondition: the reload re-uploaded";
    const auto* entryAfter = h.rs.GetMeshGPURegistry().Find(handles[0]);
    ASSERT_NE(entryAfter, nullptr) << "precondition: the handle is stable across the reload";
    ASSERT_NE(entryAfter->uploadSeq, uploadBefore) << "precondition: a new upload sequence";
    ASSERT_EQ(entryAfter->gpuMeshIndex, meshRowBefore) << "precondition: the mesh row is stable";

    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u) << "the reload notification escalates to the full lane";
    EXPECT_EQ(SnapshotBatchKeys(h), keysBefore) << "a stable-handle reload leaves the key identical";
    EXPECT_NE(StampOf(h, slot), stampBefore) << "the reload must break continuity";

    // Recovery: the frames after the reload are continuous again.
    const uint32 stampAfterReload = StampOf(h, slot);
    ASSERT_TRUE(h.PrimeToFastPath());
    EXPECT_EQ(StampOf(h, slot), stampAfterReload);
}

TEST_F(ExtractionFastPathTest, ContinuityStampMovesOnMaterialRebind)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const GUID materialB = FixedGuid(0x66);
    {
        MaterialDocument doc{};
        doc.materialName = "ContinuityMaterialB";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "surfaces/standard_surface.glsl";
        Material* matB = h.rs.Materials().Registry().Register(materialB, doc);
        ASSERT_NE(matB, nullptr);
        Material::TestFactory::SetGraphicsPipelineId(*matB, Rendering::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(*matB, 1u);
    }
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint32 slot = SlotOf(h, e);
    const uint32 stampBefore = StampOf(h, slot);

    if (auto* mr = h.world->GetComponentForWrite<MeshRenderer>(e.GetHandle()))
        mr->materialAssetGuid.Set(materialB);
    h.StepFrame();
    EXPECT_NE(StampOf(h, slot), stampBefore) << "a material rebind changes what the slot renders";
}

namespace
{

// The harness mesh as one submesh of a model whose slot material is `follow`.
void KeepHarnessFollowMaterial(ExtractionHarness& h, const GUID& follow)
{
    auto state = std::make_shared<ModelMaterialState>();
    state->FollowMaterials = {follow};
    h.rs.GetMeshGPURegistry().KeepModelMaterials(FixedGuid(0x11), state);
}

ECS::Entity SpawnFollowingRenderable(ExtractionHarness& h)
{
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    if (auto* mr = h.world->GetComponentForWrite<MeshRenderer>(e.GetHandle()))
        mr->materialAssetGuid.Clear();
    h.world->ProcessCommands();
    return e;
}

} // namespace

// A part with no material of its own draws its mesh entry's follow material: its model's slot.
TEST_F(ExtractionFastPathTest, APartWithNoMaterialDrawsItsModelsSlotMaterial)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    KeepHarnessFollowMaterial(h, h.materialGuid);
    (void)SpawnFollowingRenderable(h);

    h.StepFrame();
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u) << "a following part draws";
    EXPECT_EQ(h.extraction->GetSubmissionsForTest()[0].material, h.material);
}

// A change of the model's slot material reaches a following part on the next frame: the registry names
// the changed mesh, with no write to the part.
TEST_F(ExtractionFastPathTest, AChangedSlotMaterialRedrawsAFollowingPart)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const GUID materialB = FixedGuid(0x77);
    {
        MaterialDocument doc{};
        doc.materialName = "SlotMaterialB";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "surfaces/standard_surface.glsl";
        Material* matB = h.rs.Materials().Registry().Register(materialB, doc);
        ASSERT_NE(matB, nullptr);
        Material::TestFactory::SetGraphicsPipelineId(*matB, Rendering::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(*matB, 1u);
    }
    KeepHarnessFollowMaterial(h, h.materialGuid);
    (void)SpawnFollowingRenderable(h);
    ASSERT_TRUE(h.PrimeToFastPath());

    KeepHarnessFollowMaterial(h, materialB);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationMeshReload, 0u);
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest()[0].material->GetGuid(), materialB);
}

// A follow material that is not registered yet is pending, not unrenderable: the full lane retries it.
TEST_F(ExtractionFastPathTest, AFollowMaterialStillLoadingCountsAsPending)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    KeepHarnessFollowMaterial(h, FixedGuid(0x78));
    (void)SpawnFollowingRenderable(h);

    h.StepFrame();
    EXPECT_TRUE(h.extraction->GetSubmissionsForTest().empty());
    EXPECT_EQ(h.Stats().PendingMaterialLoad, 1u);
}

// A frame in which nothing arrives prepares no record that waits for a mesh, a material or a pipeline.
TEST_F(ExtractionFastPathTest, FramesWithoutAnArrivalPrepareNoRecordThatWaits)
{
    for (const uint32 count : {64u, 2000u})
    {
        ExtractionHarness h;
        ASSERT_TRUE(h.Initialize(m_Device, true));
        h.world->CreateBatchHandle(5, MakeTransformAt(2.0f, 0.0f, 0.0f), RendererOfAMeshThatLeft(h));
        h.world->CreateBatchHandle(count, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
        Material* const compiling = RegisterMaterialWithoutPipeline(h, FixedGuid(0x7B));
        ASSERT_NE(compiling, nullptr);
        h.world->CreateBatchHandle(count, MakeTransformAt(1.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x79)));
        h.world->CreateBatchHandle(3, MakeTransformAt(1.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x7B)));
        h.StepFrame();
        h.StepFrame();
        for (int frame = 0; frame < 4; ++frame)
        {
            h.StepFrame();
            EXPECT_EQ(h.Stats().PendingMaterialLoad, count);
            EXPECT_EQ(h.Stats().PendingPipeline, 3u);
            EXPECT_EQ(h.Stats().PendingMeshEntry, 5u);
            EXPECT_EQ(h.Stats().FastFrame, 1u) << count << " renderables, frame " << frame;
        }
        EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), static_cast<size_t>(count));

        Material::TestFactory::SetGraphicsPipelineId(*compiling, Rendering::GraphicsPipelineId{1u});
        h.StepFrame();
        EXPECT_EQ(h.Stats().DeltaFrame, 1u);
        EXPECT_EQ(RecordsWalked(h), 3u) << "the pipeline prepares only the renderers that waited for it";
        EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), static_cast<size_t>(count) + 3u);
    }
}

// The pass looks at the waiting renderers in place, so the frame asks the heap for nothing.
TEST_F(ExtractionFastPathTest, AFrameThatOnlyLooksAtWaitingRenderersAsksTheHeapForNothing)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.world->CreateBatchHandle(64, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
    h.world->CreateBatchHandle(2000, MakeTransformAt(1.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x79)));
    h.world->CreateBatchHandle(5, MakeTransformAt(2.0f, 0.0f, 0.0f), RendererOfAMeshThatLeft(h));
    Memory::Testing::SettleThreadScratch();
    for (int frame = 0; frame < 16; ++frame)
        h.StepFrame();
    ASSERT_EQ(h.Stats().PendingMaterialLoad, 2000u);
    ASSERT_EQ(h.Stats().FastFrame, 1u);

    uint64_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::Process);
        h.StepFrame();
        requests = scope.Count();
    }
    EXPECT_EQ(h.Stats().FastFrame, 1u);
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// A pending record draws on the frame its pipeline arrives, in both views, with no full pass; an edit of it in that
// same frame prepares it once; once nothing is pending, the next frame is a fast frame.
TEST_F(ExtractionFastPathTest, APendingRecordDrawsOnTheFrameItsPipelineArrivesWithoutAFullPass)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const auto secondView = h.rs.Views().AllocateView("SecondView", h.cameraId);
    h.rs.Views().SetViewWorldId(secondView, h.worldId);
    h.rs.Views().SetViewRenderLayerMask(secondView, GameEngine::Rendering::RenderLayerMask::Default());
    Material* compiling = RegisterMaterialWithoutPipeline(h, FixedGuid(0x7A));
    ASSERT_NE(compiling, nullptr);
    h.world->CreateBatchHandle(64, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
    const std::vector<EntityHandle> pending =
        h.world->CreateBatchHandle(3, MakeTransformAt(1.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x7A)));
    h.StepFrame();
    h.StepFrame();
    h.StepFrame();
    ASSERT_EQ(h.Stats().PendingPipeline, 3u);
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 128u) << "64 renderables in two views";

    Material::TestFactory::SetGraphicsPipelineId(*compiling, Rendering::GraphicsPipelineId{1u});
    (void)h.world->GetComponentForWrite<MeshRenderer>(pending[0]);
    h.StepFrame();
    EXPECT_EQ(h.Stats().DeltaFrame, 1u) << "the arrival frame is not a full pass";
    EXPECT_EQ(h.Stats().PendingPipeline, 0u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 134u) << "each pending record once in each view";
    for (const EntityHandle e : pending)
        EXPECT_NE(h.world->GetComponent<MeshGPUData>(e)->instanceIndex, 0xFFFFFFFFu);

    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u);
}

// A drawn renderable swapped to a compiling material keeps its slot and is retried on the changed-records path; a
// pending record destroyed before the pipeline arrives leaves nothing behind; the arrival draws the rest.
TEST_F(ExtractionFastPathTest, APendingRecordWithASlotOrDestroyedStaysOnTheChangedRecords)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    Material* compiling = RegisterMaterialWithoutPipeline(h, FixedGuid(0x7C));
    ASSERT_NE(compiling, nullptr);
    const std::vector<EntityHandle> drawn =
        h.world->CreateBatchHandle(64, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(h));
    const std::vector<EntityHandle> pending =
        h.world->CreateBatchHandle(2, MakeTransformAt(1.0f, 0.0f, 0.0f), RendererWithMaterial(h, FixedGuid(0x7C)));
    h.StepFrame();
    h.StepFrame();
    h.world->GetComponentForWrite<MeshRenderer>(drawn[0])->materialAssetGuid.Set(FixedGuid(0x7C));
    h.StepFrame();
    ASSERT_EQ(h.Stats().PendingPipeline, 3u);
    const uint32 keptSlot = h.world->GetComponent<MeshGPUData>(drawn[0])->instanceIndex;
    ASSERT_NE(keptSlot, 0xFFFFFFFFu) << "a pending record keeps its slot";
    EXPECT_NE(h.rs.GetGPUScene()->GetInstances()[keptSlot].meshIndex, 0xFFFFFFFFu)
        << "a pending record keeps its row until it can be drawn anew";
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 63u);

    h.world->DestroyEntityImmediate(pending[1]);
    h.StepFrame();
    EXPECT_EQ(h.Stats().DeltaFrame, 1u) << "the destroy frame is not a full pass";
    EXPECT_EQ(h.Stats().PendingPipeline, 2u);
    EXPECT_LT(RecordsWalked(h), 65u) << "the destroy re-prepares the changed chunk and the retries, not every record";

    Material::TestFactory::SetGraphicsPipelineId(*compiling, Rendering::GraphicsPipelineId{1u});
    h.StepFrame();
    EXPECT_EQ(h.Stats().DeltaFrame, 1u) << "the arrival frame is not a full pass";
    EXPECT_EQ(h.Stats().PendingPipeline, 0u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), 65u);
    EXPECT_EQ(h.world->GetComponent<MeshGPUData>(drawn[0])->instanceIndex, keptSlot);
    EXPECT_NE(h.world->GetComponent<MeshGPUData>(pending[0])->instanceIndex, 0xFFFFFFFFu);

    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u);
}

// A part waits for the material that its model names. When the model names another one, which is here, the part draws.
TEST_F(ExtractionFastPathTest, APartThatWaitsForAMaterialDrawsWhenItsModelNamesAnotherOne)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    KeepHarnessFollowMaterial(h, FixedGuid(0x79));
    (void)SpawnFollowingRenderable(h);
    h.StepFrame();
    h.StepFrame();
    h.StepFrame();
    ASSERT_EQ(h.Stats().PendingMaterialLoad, 1u) << "precondition: the material of the model is not registered";
    ASSERT_EQ(h.Stats().FastFrame, 1u);

    KeepHarnessFollowMaterial(h, h.materialGuid);
    h.StepFrame();
    EXPECT_EQ(h.Stats().PendingMaterialLoad, 0u);
    EXPECT_EQ(h.Stats().DeltaFrame, 1u);
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest()[0].material, h.material);
}

// A model that gains a slot material for a submesh (a reload of a file that adds the material) reaches a
// part that drew nothing before: the first follow material after the entry's registration is a mesh change.
TEST_F(ExtractionFastPathTest, APartThatDrewNothingDrawsWhenItsModelGainsASlotMaterial)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    KeepHarnessFollowMaterial(h, GUID::Null());
    (void)SpawnFollowingRenderable(h);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_TRUE(h.extraction->GetSubmissionsForTest().empty()) << "precondition: no slot material, no draw";

    KeepHarnessFollowMaterial(h, h.materialGuid);
    h.StepFrame();
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationMeshReload, 0u);
    ASSERT_EQ(h.extraction->GetSubmissionsForTest().size(), 1u);
    EXPECT_EQ(h.extraction->GetSubmissionsForTest()[0].material, h.material);
}

namespace
{
// The heap requests of the extraction on one requested full frame. The full lane
// rebuilds the always-refresh subset on every such frame.
uint64_t CountRequestedFullFrame(ExtractionHarness& h)
{
    h.extraction->RequestFullExtractionNextFrame();
    h.world->ProcessCommands();
    h.hierarchy.Update(*h.world, kDt);
    // An app frame starts a builder frame, so its submit buffers reuse their capacity. Without
    // one they grow from frame to frame, and the count would measure that growth.
    h.rs.GetWorldDrawBuilder().BeginFrame();
    uint64_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        h.extraction->Update(*h.world, kDt);
        requests = scope.Count();
    }
    h.world->SwapComponentDirtyFeed();
    EXPECT_EQ(h.Stats().FastFrame, 0u) << "the counted frame took the fast lane";
    EXPECT_EQ(h.Stats().DeltaFrame, 0u) << "the counted frame took the delta lane";
    return requests;
}

struct FullLaneRequests
{
    uint64_t steady = 0;
    uint64_t afterNewHighestIndex = 0;
};

// 64 renderables; the first `carriers` of them have an AnimatorRef. Then a carrier
// with a new highest entity index joins, and two more full frames are counted.
FullLaneRequests CountFullLaneRequests(Rendering::IDevice* device, uint32 carriers)
{
    constexpr uint32 kRenderables = 64;
    ExtractionHarness h;
    if (!h.Initialize(device, true))
    {
        ADD_FAILURE() << "the harness did not initialize";
        return {};
    }
    for (uint32 i = 0; i < kRenderables; ++i)
    {
        ECS::Entity e = h.SpawnRenderable(static_cast<float>(i), 0.0f, 0.0f);
        if (i < carriers)
            e.Set(AnimatorRef{});
    }
    h.world->ProcessCommands();
    EXPECT_TRUE(h.PrimeToFastPath(8));
    Memory::Testing::SettleThreadScratch();

    // Consecutive full frames alternate between two request counts, so each count
    // covers two frames. The uncounted full frames absorb one-time growth.
    FullLaneRequests counts;
    for (int frame = 0; frame < 3; ++frame)
        CountRequestedFullFrame(h);
    counts.steady = CountRequestedFullFrame(h) + CountRequestedFullFrame(h);
    ECS::Entity joiner = h.SpawnRenderable(-1.0f, 0.0f, 0.0f);
    joiner.Set(AnimatorRef{});
    h.StepFrame();
    CountRequestedFullFrame(h);
    counts.afterNewHighestIndex = CountRequestedFullFrame(h) + CountRequestedFullFrame(h);
    return counts;
}
} // namespace

// The full lane rebuilds the always-refresh subset in storage the system keeps: a
// full frame asks the heap as often with 64 carriers as with 4. A new highest entity
// index can grow that storage once, not on each later full frame.
TEST_F(ExtractionFastPathTest, FullLaneRebuildsTheAlwaysRefreshSubsetWithNoRequestPerCarrier)
{
    const FullLaneRequests few = CountFullLaneRequests(m_Device, 4u);
    const FullLaneRequests many = CountFullLaneRequests(m_Device, 64u);
    RecordProperty("FullLaneRequestsFourCarriers", static_cast<int>(few.steady));
    RecordProperty("FullLaneRequestsSixtyFourCarriers", static_cast<int>(many.steady));
    RecordProperty("FullLaneRequestsFourCarriersAfterJoin", static_cast<int>(few.afterNewHighestIndex));
    RecordProperty("FullLaneRequestsSixtyFourCarriersAfterJoin", static_cast<int>(many.afterNewHighestIndex));
    EXPECT_EQ(many.steady, few.steady) << "a full frame with 64 carriers asks " << many.steady
                                       << " times, with 4 carriers " << few.steady << " times";
    EXPECT_EQ(few.afterNewHighestIndex, few.steady);
    EXPECT_EQ(many.afterNewHighestIndex, many.steady);
}

// An override gives a row another mesh row and a far sphere. The row keeps its own sphere and bias; the far sphere is
// the override's in the row's frame, follows a moved row, and changes on a skipped row. Without the override the row
// draws its own mesh row.
TEST_F(ExtractionFastPathTest, ARowOverrideKeepsTheRowsOwnSphereAndBiasAndSetsItsFarSphere)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    ECS::Entity part = h.SpawnRenderable(4.0f, 0.0f, 2.0f);
    ASSERT_TRUE(h.PrimeToFastPath());
    MeshGPURegistry& meshes = h.rs.GetMeshGPURegistry();
    const uint32 ownRow = meshes.Find(h.meshHandle)->gpuMeshIndex;
    const auto* meshGpu = h.world->GetComponent<MeshGPUData>(part.GetHandle());
    ASSERT_NE(meshGpu, nullptr);
    const GPUInstance own = h.rs.GetGPUScene()->GetInstances()[meshGpu->instanceIndex];

    MeshGPURowOverride grouped;
    grouped.FarTerms = 0x4E003C00u;
    const MeshGPUHandle groupedRow = meshes.AcquireDerivedRow(h.meshHandle, grouped);
    ASSERT_TRUE(groupedRow.IsValid());
    const Mathematics::Vector3 farCenter(0.0f, 3.0f, 0.0f);
    constexpr float kFarRadius = 6.0f;
    InstanceRowOverrides overrides;
    overrides.Assign({{part.GetHandle(), groupedRow, farCenter, kFarRadius, -1.5f}});
    h.world->SetSingleton(InstanceRowOverridesState{&overrides});

    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 0u);
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationRowOverrides, 0u);
    const GPUInstance& row = h.rs.GetGPUScene()->GetInstances()[meshGpu->instanceIndex];
    EXPECT_EQ(row.meshIndex, meshes.Find(groupedRow)->gpuMeshIndex);
    EXPECT_EQ(row.boundingRadius, own.boundingRadius) << "the row takes the far sphere's radius";
    EXPECT_EQ(row.boundingCenter.x, own.boundingCenter.x);
    EXPECT_EQ(row.boundingCenter.y, own.boundingCenter.y) << "the row takes the far sphere's center";
    EXPECT_EQ(row.boundingCenter.z, own.boundingCenter.z);
    EXPECT_EQ(row.lodBias, own.lodBias) << "the row takes the far decision's bias";
    ASSERT_GT(h.rs.GetGPUScene()->GetFarSpheres().size(), meshGpu->instanceIndex);
    const GPUFarSphere far = h.rs.GetGPUScene()->GetFarSpheres()[meshGpu->instanceIndex];
    EXPECT_FLOAT_EQ(far.center.x, 4.0f);
    EXPECT_FLOAT_EQ(far.center.y, 3.0f);
    EXPECT_FLOAT_EQ(far.center.z, 2.0f);
    EXPECT_EQ(far.radius, kFarRadius);
    EXPECT_EQ(far.lodBias, -1.5f);
    const auto submissions = h.extraction->GetSubmissionsForTest();
    ASSERT_FALSE(submissions.empty());
    EXPECT_TRUE(std::all_of(submissions.begin(), submissions.end(),
                            [groupedRow](const WorldSubmissionRecord& record) { return record.meshHandle == groupedRow; }));
    ASSERT_TRUE(h.PrimeToFastPath()) << "the bound part stays on the fast lane once its row is written";

    // A moving placement: the fast lane writes the moved row from its caches and moves the far sphere with it.
    part.Set(MakeTransformAt(9.0f, 0.0f, 2.0f));
    h.StepFrame();
    EXPECT_NE(h.Stats().FastFrame, 0u) << "a moved part is patched on the fast lane";
    const GPUInstance moved = h.rs.GetGPUScene()->GetInstances()[meshGpu->instanceIndex];
    EXPECT_EQ(moved.meshIndex, meshes.Find(groupedRow)->gpuMeshIndex);
    EXPECT_FLOAT_EQ(moved.boundingCenter.x, own.boundingCenter.x + 5.0f);
    EXPECT_EQ(moved.boundingCenter.y, own.boundingCenter.y);
    EXPECT_EQ(moved.boundingRadius, own.boundingRadius);
    EXPECT_EQ(moved.lodBias, own.lodBias);
    const GPUFarSphere movedFar = h.rs.GetGPUScene()->GetFarSpheres()[meshGpu->instanceIndex];
    EXPECT_FLOAT_EQ(movedFar.center.x, 9.0f) << "the far sphere stayed where the part was";
    EXPECT_FLOAT_EQ(movedFar.center.y, 3.0f);
    EXPECT_EQ(movedFar.radius, kFarRadius);
    EXPECT_EQ(movedFar.lodBias, -1.5f) << "the moved row lost the far bias";
    ASSERT_TRUE(h.PrimeToFastPath());
    const GPUInstance settled = h.rs.GetGPUScene()->GetInstances()[meshGpu->instanceIndex];

    // Another far bias on the same mesh row: the full pass skips the unchanged row and writes its far sphere.
    overrides.Assign({{part.GetHandle(), groupedRow, farCenter, kFarRadius, -0.5f}});
    h.StepFrame();
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationRowOverrides, 0u);
    EXPECT_EQ(std::memcmp(&h.rs.GetGPUScene()->GetInstances()[meshGpu->instanceIndex], &settled, sizeof(GPUInstance)),
              0)
        << "a new far bias rewrote the row";
    const GPUFarSphere rebiased = h.rs.GetGPUScene()->GetFarSpheres()[meshGpu->instanceIndex];
    EXPECT_EQ(rebiased.lodBias, -0.5f) << "the skipped row kept the far sphere of the former bias";
    EXPECT_EQ(rebiased.radius, kFarRadius);
    ASSERT_TRUE(h.PrimeToFastPath());

    overrides.Assign({});
    h.StepFrame();
    EXPECT_NE(h.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationRowOverrides, 0u);
    const GPUInstance& restored = h.rs.GetGPUScene()->GetInstances()[meshGpu->instanceIndex];
    EXPECT_EQ(restored.meshIndex, ownRow);
    EXPECT_EQ(restored.lodBias, own.lodBias);
    EXPECT_EQ(restored.boundingCenter.y, own.boundingCenter.y);
    meshes.ReleaseDerivedRow(groupedRow);
}

// Each full pass and each structural delta pass hashes every prepared record's
// digest term once and produces the same content digest as the full-only lane.
TEST_F(ExtractionFastPathTest, FullAndDeltaPassesHashEachPreparedRecordDigestOnce)
{
    constexpr uint32 kSlottedCount = 16u;
    constexpr uint32 kPendingCount = 2u;
    constexpr uint32 kTotalCount = kSlottedCount + kPendingCount;
    const GUID compilingGuid = FixedGuid(0x7Du);

    ExtractionHarness harness;
    ExtractionHarness reference;
    ASSERT_TRUE(harness.Initialize(m_Device, true));
    ASSERT_TRUE(reference.Initialize(m_Device, false));

    Material* harnessCompiling = RegisterMaterialWithoutPipeline(harness, compilingGuid);
    Material* referenceCompiling = RegisterMaterialWithoutPipeline(reference, compilingGuid);
    ASSERT_NE(harnessCompiling, nullptr);
    ASSERT_NE(referenceCompiling, nullptr);

    std::vector<ECS::Entity> harnessSlotted;
    std::vector<ECS::Entity> referenceSlotted;
    harnessSlotted.reserve(kSlottedCount);
    referenceSlotted.reserve(kSlottedCount);
    for (uint32 index = 0u; index < kSlottedCount; ++index)
    {
        ECS::Entity harnessEntity = harness.SpawnRenderable(static_cast<float>(index), 0.0f, 0.0f);
        ECS::Entity referenceEntity = reference.SpawnRenderable(static_cast<float>(index), 0.0f, 0.0f);
        if ((index & 1u) != 0u)
        {
            harnessEntity.Set(GIEmitter{});
            referenceEntity.Set(GIEmitter{});
        }
        harnessSlotted.push_back(harnessEntity);
        referenceSlotted.push_back(referenceEntity);
    }
    harness.world->CreateBatchHandle(kPendingCount, MakeTransformAt(1.0f, 0.0f, 0.0f),
                                     RendererWithMaterial(harness, compilingGuid));
    reference.world->CreateBatchHandle(kPendingCount, MakeTransformAt(1.0f, 0.0f, 0.0f),
                                       RendererWithMaterial(reference, compilingGuid));

    // Initial full pass: both slotted and pending slotless records hash once each.
    harness.StepFrame();
    reference.StepFrame();
    ASSERT_EQ(harness.Stats().FastFrame, 0u);
    ASSERT_EQ(harness.Stats().DeltaFrame, 0u);
    ASSERT_EQ(harness.Stats().RecordCount, kTotalCount);
    EXPECT_EQ(harness.Stats().DigestTermsHashed, kTotalCount);
    EXPECT_EQ(harness.rs.GetWorldRenderContentDigest(harness.worldId),
              reference.rs.GetWorldRenderContentDigest(reference.worldId));

    // Advance one frame so the probe gates settle before triggering the delta lane.
    harness.StepFrame();
    reference.StepFrame();

    // Mutate one slotted renderable while pending records remain: delta pass hashes each delta record once.
    harness.world->GetComponentForWrite<MeshRenderer>(harnessSlotted[0].GetHandle())->shadowCasting = ShadowCasting::Off;
    reference.world->GetComponentForWrite<MeshRenderer>(referenceSlotted[0].GetHandle())->shadowCasting =
        ShadowCasting::Off;
    harness.StepFrame();
    reference.StepFrame();
    ASSERT_EQ(harness.Stats().DeltaFrame, 1u);
    const uint32 deltaPrepared = harness.Stats().DeltaPreparedCount;
    ASSERT_GT(deltaPrepared, 0u);
    EXPECT_EQ(harness.Stats().DigestTermsHashed, deltaPrepared);
    EXPECT_EQ(harness.rs.GetWorldRenderContentDigest(harness.worldId),
              reference.rs.GetWorldRenderContentDigest(reference.worldId));

    // Resolve the compiling material: pending records acquire slots on a delta pass and match the full lane.
    Material::TestFactory::SetGraphicsPipelineId(*harnessCompiling, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGraphicsPipelineId(*referenceCompiling, Rendering::GraphicsPipelineId{1u});
    harness.StepFrame();
    reference.StepFrame();
    ASSERT_EQ(harness.Stats().DeltaFrame, 1u);
    EXPECT_EQ(harness.Stats().DigestTermsHashed, harness.Stats().DeltaPreparedCount);
    EXPECT_EQ(harness.rs.GetWorldRenderContentDigest(harness.worldId),
              reference.rs.GetWorldRenderContentDigest(reference.worldId));

    // Settled fast frame hashes zero digest terms and replays the same digest.
    harness.StepFrame();
    reference.StepFrame();
    ASSERT_EQ(harness.Stats().FastFrame, 1u);
    EXPECT_EQ(harness.Stats().DigestTermsHashed, 0u);
    EXPECT_EQ(harness.rs.GetWorldRenderContentDigest(harness.worldId),
              reference.rs.GetWorldRenderContentDigest(reference.worldId));

    // Forced full pass with all records slotted hashes each record once.
    harness.extraction->RequestFullExtractionNextFrame();
    harness.StepFrame();
    reference.StepFrame();
    ASSERT_EQ(harness.Stats().FastFrame, 0u);
    ASSERT_EQ(harness.Stats().DeltaFrame, 0u);
    EXPECT_EQ(harness.Stats().DigestTermsHashed, kTotalCount);
    EXPECT_EQ(harness.rs.GetWorldRenderContentDigest(harness.worldId),
              reference.rs.GetWorldRenderContentDigest(reference.worldId));
}

namespace
{
uint64_t CountWarmVolumeFrame(ExtractionHarness& h)
{
    Memory::Testing::SettleThreadScratch();
    h.world->ProcessCommands();
    EXPECT_TRUE(h.PrimeToFastPath());
    h.StepFrame();

    h.world->ProcessCommands();
    h.hierarchy.Update(*h.world, kDt);
    // Start a frame as the app does. It starts a builder frame, so earlier submissions do not grow its buffers,
    // and it empties the frame's per-world lists.
    h.rs.BeginWorldDrawFrame();
    uint64_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        h.extraction->Update(*h.world, kDt);
        requests = scope.Count();
    }
    h.world->SwapComponentDirtyFeed();
    EXPECT_EQ(h.Stats().FastFrame, 1u) << "the counted frame is not a fast frame";
    return requests;
}

// The view's camera reads every volume layer. Priorities fall with each entry, so a stack takes the index sort.
uint64_t CountWarmFrameWithPostProcessVolumes(Rendering::IDevice* device, uint32 volumes)
{
    ExtractionHarness h;
    if (!h.Initialize(device, true))
    {
        ADD_FAILURE() << "the harness did not initialize";
        return 0;
    }
    h.rs.Views().SetCameraVolumeLayers(h.cameraId, GameEngine::Rendering::RenderLayerMask::All());
    (void)h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    for (uint32 i = 0; i < volumes; ++i)
    {
        ECS::Entity volume = h.world->Create();
        volume.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
        Components::PostProcessVolume settings{};
        settings.Priority = -static_cast<int32>(i);
        volume.Set(settings);
    }
    return CountWarmVolumeFrame(h);
}

// A local volume at the origin whose fog density tells it apart in a fog list.
ECS::Entity SpawnLocalFogVolume(ExtractionHarness& h, RenderLayerMask layers, float density)
{
    ECS::Entity e = h.world->Create();
    e.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    Components::PostProcessVolume volume{};
    volume.IsGlobal = false;
    volume.VolumeLayers = layers;
    e.Set(volume);
    Components::VolumetricFogEffect fog{};
    fog.Density = density;
    e.Set(fog);
    return e;
}

std::vector<float> FogDensities(std::span<const VolumetricFogLocalVolume> volumes)
{
    std::vector<float> densities;
    for (const VolumetricFogLocalVolume& volume : volumes)
        densities.push_back(volume.density);
    return densities;
}

// The world's list, the harness view's list and the list of `second`, a view with no world binding.
void ExpectFogLists(ExtractionHarness& h, ViewId second, const std::vector<float>& densities)
{
    EXPECT_EQ(FogDensities(h.rs.GetWorldVolumetricFogVolumes(h.worldId)), densities) << "the world's list";
    EXPECT_EQ(FogDensities(h.rs.GetEffectiveVolumetricFogVolumes(h.viewId, h.worldId)), densities)
        << "the harness view's list";
    EXPECT_EQ(FogDensities(h.rs.GetEffectiveVolumetricFogVolumes(second, 0u)), densities) << "the second view's list";
}
} // namespace

// With no local fog list, ordering a stack of global volumes costs no heap requests on a warm frame.
TEST_F(ExtractionFastPathTest, AGlobalPostProcessVolumeAddsNoRequestToAWarmFrame)
{
    const uint64_t withoutVolume = CountWarmFrameWithPostProcessVolumes(m_Device, 0u);
    const uint64_t withVolume = CountWarmFrameWithPostProcessVolumes(m_Device, 1u);
    const uint64_t withStack = CountWarmFrameWithPostProcessVolumes(m_Device, 64u);
    RecordProperty("WarmFrameRequestsWithoutVolume", static_cast<int>(withoutVolume));
    RecordProperty("WarmFrameRequestsWithVolume", static_cast<int>(withVolume));
    RecordProperty("WarmFrameRequestsWithStack", static_cast<int>(withStack));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(withVolume, withoutVolume);
    EXPECT_EQ(withStack, withoutVolume);
}

TEST_F(ExtractionFastPathTest, MainCameraReusesTheWorldFogListOnlyWhenItSeesEveryVolume)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    (void)h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    (void)SpawnLocalFogVolume(h, RenderLayerMask::Default(), 1.0f);
    (void)SpawnLocalFogVolume(h, RenderLayerMask::FromLayer(1), 1.0f);
    auto& views = h.rs.Views();
    ViewRegistry::CameraExposure sensor{};
    sensor.FocusDistance = 23.0f;
    views.SetCameraExposure(h.cameraId, sensor);
    const uint64_t worldOnly = CountWarmVolumeFrame(h);

    // A filtered view needs its own list. Switching back must discard the stale override.
    views.SetCameraVolumeLayers(h.cameraId, RenderLayerMask::Default());
    h.StepFrame();
    ASSERT_EQ(h.rs.GetEffectiveVolumetricFogVolumes(h.viewId, h.worldId).size(), 1u);
    views.SetCameraVolumeLayers(h.cameraId, RenderLayerMask::All());
    const uint64_t withView = CountWarmVolumeFrame(h);
    const auto world = h.rs.GetWorldVolumetricFogVolumes(h.worldId);
    const auto camera = h.rs.GetEffectiveVolumetricFogVolumes(h.viewId, h.worldId);
    ASSERT_EQ(world.size(), 2u);
    ASSERT_EQ(camera.size(), world.size());
    EXPECT_EQ(camera.data(), world.data());
    const auto* settings = views.FindViewPostProcessOverride(h.viewId);
    ASSERT_NE(settings, nullptr);
    EXPECT_FLOAT_EQ(settings->DofFocusDistance, sensor.FocusDistance);
    EXPECT_FLOAT_EQ(h.rs.GetWorldPostProcessSettings(h.worldId).DofFocusDistance,
                    ViewRegistry::CameraExposure{}.FocusDistance);
    RecordProperty("WarmFogWorld", static_cast<int>(worldOnly));
    RecordProperty("WarmFogWithView", static_cast<int>(withView));
    if (Memory::Testing::kEngineAllocationsCounted)
        EXPECT_EQ(withView, worldOnly);

    // A view with no world binding cannot find this list through its own world ID.
    const auto unbound = views.AllocateView("Unbound", h.cameraId);
    h.StepFrame();
    EXPECT_EQ(h.rs.GetEffectiveVolumetricFogVolumes(unbound, 0u).size(), 2u);

    // Even an all-layer camera misses a volume on no layer. The world ignores layer masks.
    (void)SpawnLocalFogVolume(h, RenderLayerMask::None(), 1.0f);
    h.StepFrame();
    EXPECT_EQ(h.rs.GetWorldVolumetricFogVolumes(h.worldId).size(), 3u);
    EXPECT_EQ(h.rs.GetEffectiveVolumetricFogVolumes(h.viewId, h.worldId).size(), 2u);
}

// The world's local fog list and the own list of each filtered view keep their storage: a warm frame with a
// local fog volume asks the heap for nothing, also after a second volume joins. Every list shows a joined volume,
// a removed volume and an edit that keeps the count in the next frame.
TEST_F(ExtractionFastPathTest, LocalFogListsAskNoHeapOnWarmFramesAndFollowAJoinAndARemoval)
{
    constexpr uint32 kWarmFrames = 4;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    (void)h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    ECS::Entity first = SpawnLocalFogVolume(h, RenderLayerMask::Default(), 1.0f);
    auto& views = h.rs.Views();
    // A filtered camera: its view and a second view with no world binding each resolve a list of their own.
    views.SetCameraVolumeLayers(h.cameraId, RenderLayerMask::Default());
    const ViewId second = views.AllocateView("Second", h.cameraId);

    uint64_t oneVolume = 0;
    for (uint32 frame = 0; frame < kWarmFrames; ++frame)
        oneVolume += CountWarmVolumeFrame(h);
    ASSERT_NE(views.FindViewVolumetricFogVolumesOverride(h.viewId), nullptr) << "the view reads the world's list";
    ASSERT_NE(views.FindViewVolumetricFogVolumesOverride(second), nullptr) << "the second view reads no own list";
    ExpectFogLists(h, second, {1.0f});

    ECS::Entity joined = SpawnLocalFogVolume(h, RenderLayerMask::Default(), 2.0f);
    h.world->ProcessCommands();
    h.StepFrame();
    ExpectFogLists(h, second, {1.0f, 2.0f});
    uint64_t twoVolumes = 0;
    for (uint32 frame = 0; frame < kWarmFrames; ++frame)
        twoVolumes += CountWarmVolumeFrame(h);
    ExpectFogLists(h, second, {1.0f, 2.0f});

    h.world->DestroyEntity(joined.GetHandle());
    h.world->ProcessCommands();
    h.StepFrame();
    ExpectFogLists(h, second, {1.0f});

    // An edit that keeps the count reaches every kept list in the next frame.
    Components::VolumetricFogEffect denser{};
    denser.Density = 3.0f;
    first.Set(denser);
    h.world->ProcessCommands();
    h.StepFrame();
    ExpectFogLists(h, second, {3.0f});

    RecordProperty("WarmFogRequestsOneVolume", static_cast<int>(oneVolume));
    RecordProperty("WarmFogRequestsTwoVolumes", static_cast<int>(twoVolumes));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(oneVolume, 0u) << "warm frames with one local fog volume asked the heap";
    EXPECT_EQ(twoVolumes, 0u) << "warm frames with two local fog volumes asked the heap";
}

TEST_F(ExtractionFastPathTest, EqualPriorityVolumesKeepTheirOrderForTheWorldAndTheCamera)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Views().SetCameraVolumeLayers(h.cameraId, GameEngine::Rendering::RenderLayerMask{0x1u});
    // Even entries win over odd ones. The camera skips the last even entry.
    for (uint32 i = 0; i < 64u; ++i)
    {
        ECS::Entity volume = h.world->Create();
        volume.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
        Components::PostProcessVolume settings{};
        settings.Priority = (i % 2u == 0u) ? 1 : -1;
        settings.VolumeLayers = GameEngine::Rendering::RenderLayerMask{i == 62u ? 0x2u : 0x1u};
        volume.Set(settings);
        Components::VignetteEffect vignette{};
        vignette.Intensity = static_cast<float>(i) / 64.0f;
        volume.Set(vignette);
    }
    h.StepFrame();

    EXPECT_FLOAT_EQ(h.rs.GetWorldPostProcessSettings(h.worldId).VignetteIntensity, 62.0f / 64.0f);
    const auto* camera = h.rs.Views().FindViewPostProcessOverride(h.viewId);
    ASSERT_NE(camera, nullptr);
    EXPECT_FLOAT_EQ(camera->VignetteIntensity, 60.0f / 64.0f);
}

// The reflections limit lowers what the volumes ask for, in the world's settings and in a camera's own, from the next
// frame on. It never raises a value, and the scene's own values come back when it is lifted.
TEST_F(ExtractionFastPathTest, TheReflectionsLimitLowersAVolumesReflectionsForTheWorldAndTheCamera)
{
    using Limit = ScreenSpaceReflectionsLimit;
    using Components::SssrSampleQuality;
    struct Case
    {
        SssrSampleQuality Authored;
        Limit Set;
        bool Active;
        SssrSampleQuality Drawn;
    };
    constexpr Case kCases[] = {
        {SssrSampleQuality::High, Limit::High, true, SssrSampleQuality::High},
        {SssrSampleQuality::High, Limit::Medium, true, SssrSampleQuality::Medium},
        {SssrSampleQuality::High, Limit::Low, true, SssrSampleQuality::Low},
        {SssrSampleQuality::High, Limit::Off, false, SssrSampleQuality::High},
        {SssrSampleQuality::Low, Limit::High, true, SssrSampleQuality::Low},
        {SssrSampleQuality::Low, Limit::Medium, true, SssrSampleQuality::Low},
        {SssrSampleQuality::Medium, Limit::High, true, SssrSampleQuality::Medium},
    };
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Views().SetCameraVolumeLayers(h.cameraId, GameEngine::Rendering::RenderLayerMask{0x1u});
    ECS::Entity volume = h.world->Create();
    volume.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    Components::PostProcessVolume layers{};
    layers.VolumeLayers = GameEngine::Rendering::RenderLayerMask{0x1u};
    volume.Set(layers);
    const auto expectDrawn = [&h](bool active, SssrSampleQuality quality)
    {
        const auto* camera = h.rs.Views().FindViewPostProcessOverride(h.viewId);
        ASSERT_NE(camera, nullptr) << "control: the camera has settings of its own";
        for (const PostProcessSettings* settings : {&h.rs.GetWorldPostProcessSettings(h.worldId), camera})
        {
            EXPECT_EQ(settings->IsSSSRActive(), active);
            EXPECT_EQ(settings->SSSRSampleQuality, static_cast<int32>(quality));
        }
    };

    for (const Case& c : kCases)
    {
        SCOPED_TRACE(::testing::Message() << "authored " << static_cast<int>(c.Authored) << ", limit "
                                          << static_cast<int>(c.Set));
        Components::ScreenSpaceReflectionsEffect effect{};
        effect.SampleQuality = c.Authored;
        volume.Set(effect);
        h.rs.SetReflectionsLimit(c.Set);
        h.world->ProcessCommands();
        h.StepFrame();
        expectDrawn(c.Active, c.Drawn);
    }

    // Nothing but the limit changes: down, off and up again in a still scene.
    for (const Limit limit : {Limit::Low, Limit::Off, Limit::High})
    {
        SCOPED_TRACE(::testing::Message() << "still scene that asks for Medium, limit " << static_cast<int>(limit));
        h.rs.SetReflectionsLimit(limit);
        h.StepFrame();
        expectDrawn(limit != Limit::Off, limit == Limit::Low ? SssrSampleQuality::Low : SssrSampleQuality::Medium);
    }
}

// A scene can hold a global volume on an entity with no Transform. The volume's add places the Transform that the
// volume requires, so the extraction reads the volume and its effect applies.
TEST_F(ExtractionFastPathTest, AGlobalPostProcessVolumeAddedWithoutATransformApplies)
{
    constexpr float kAuthoredVignette = 0.5f;
    ASSERT_NE(PostProcessSettings{}.VignetteIntensity, kAuthoredVignette) << "control: the authored value is no default";
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));

    // An entity with no component, then the volume, then its effect.
    const ECS::EntityHandle volume = h.world->CreateEntity();
    h.world->AddComponentImmediate(volume, Components::PostProcessVolume{});
    Components::VignetteEffect vignette{};
    vignette.Intensity = kAuthoredVignette;
    h.world->AddComponentImmediate(volume, vignette);
    h.StepFrame();

    EXPECT_TRUE(h.world->HasComponent<Components::Transform>(volume));
    EXPECT_FLOAT_EQ(h.rs.GetWorldPostProcessSettings(h.worldId).VignetteIntensity, kAuthoredVignette);
}

// A world's post-process settings hold for the frame that published them. A world that does not publish in the
// next frame reads the defaults, also when another world publishes in that frame.
TEST_F(ExtractionFastPathTest, AWorldThatDoesNotPublishInAFrameReadsTheDefaultPostProcessSettings)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const uint64_t silentWorld = 9ull;
    const uint64_t publishingWorld = 3ull;
    PostProcessSettings published{};

    h.rs.BeginWorldDrawFrame();
    published.Exposure = 2.0f;
    h.rs.SetWorldPostProcessSettings(silentWorld, published);
    published.Exposure = 4.0f;
    h.rs.SetWorldPostProcessSettings(publishingWorld, published);
    ASSERT_FLOAT_EQ(h.rs.GetWorldPostProcessSettings(silentWorld).Exposure, 2.0f) << "control: the publish is read";

    h.rs.BeginWorldDrawFrame();
    published.Exposure = 6.0f;
    h.rs.SetWorldPostProcessSettings(publishingWorld, published);

    EXPECT_FLOAT_EQ(h.rs.GetWorldPostProcessSettings(silentWorld).Exposure, PostProcessSettings{}.Exposure)
        << "the last frame's settings of a world that did not publish are not read";
    EXPECT_FLOAT_EQ(h.rs.GetWorldPostProcessSettings(publishingWorld).Exposure, 6.0f);
}

// A world's shadow settings hold for the frame that published them. A world that does not publish in the next frame
// reads the defaults, also when another world publishes in that frame.
TEST_F(ExtractionFastPathTest, AWorldThatDoesNotPublishInAFrameReadsTheDefaultShadowSettings)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const uint64_t silentWorld = 9ull;
    const uint64_t publishingWorld = 3ull;
    ResolvedShadowSettings published{};
    published.HasOverride = true;

    h.rs.BeginWorldDrawFrame();
    published.MaxShadowDistance = 20.0f;
    h.rs.SetWorldShadowSettings(silentWorld, published);
    published.MaxShadowDistance = 40.0f;
    h.rs.SetWorldShadowSettings(publishingWorld, published);
    ASSERT_TRUE(h.rs.GetWorldShadowSettings(silentWorld).HasOverride) << "control: the publish is read";

    h.rs.BeginWorldDrawFrame();
    published.MaxShadowDistance = 60.0f;
    h.rs.SetWorldShadowSettings(publishingWorld, published);

    EXPECT_FALSE(h.rs.GetWorldShadowSettings(silentWorld).HasOverride)
        << "the last frame's settings of a world that did not publish are not read";
    EXPECT_FLOAT_EQ(h.rs.GetWorldShadowSettings(silentWorld).MaxShadowDistance,
                    ResolvedShadowSettings{}.MaxShadowDistance);
    EXPECT_FLOAT_EQ(h.rs.GetWorldShadowSettings(publishingWorld).MaxShadowDistance, 60.0f);
}

namespace
{
// The draw records that the scatter wrote for the main view in the newest completed frame: the head and tail
// record sums of its stats row. nullopt when the reading holds no slice of the view.
std::optional<uint64> MainViewDrawRecords(const GPUDrawStreamBuilder& builder, ViewId view)
{
    std::optional<uint64> records;
    for (const GPUDrawStreamBuilder::ShadowArcSliceStat& slice : builder.GetShadowArcStats())
        if (slice.viewId == static_cast<uint32_t>(view) && slice.cascadeIndex == GPUDrawStreamBuilder::kCascadeIndexNone)
            records = records.value_or(0u) + slice.passedCasters;
    return records;
}
} // namespace

// Each tree of a forest is a root and two renderer children, all in the view. Every renderer gets a GPU scene
// row, a submission and, after the GPU culling and the scatter, one draw record: no stage drops a row.
TEST_F(ExtractionFastPathTest, EveryRendererOfAForestReachesADrawRecord)
{
    constexpr uint32 kTrees = 1000u;
    constexpr uint32 kRenderers = 2u * kTrees;
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);

    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    h.rs.Views().SetViewCullingStrategy(h.viewId, std::make_shared<FrustumCullingStrategy>());
    GPUDrawStreamBuilder* builder = h.rs.GetDrawStreamBuilder();
    ASSERT_NE(builder, nullptr);
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << "draw_command_scatter.shaderpkg unavailable";

    MeshRenderer renderer{};
    renderer.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    renderer.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    renderer.materialAssetGuid.Set(h.materialGuid);
    for (uint32 t = 0; t < kTrees; ++t)
    {
        ECS::Entity root = h.world->Create(MakeTransformAt(0.0f, 0.0f, 0.5f));
        for (int child = 0; child < 2; ++child)
        {
            ECS::Entity part = h.world->Create(MakeTransformAt(0.0f, 0.0f, 0.0f));
            part.Set(Parent{root.GetHandle()});
            part.Set(renderer);
        }
    }
    h.world->ProcessCommands();

    RenderGraph::Test::FramePools pools(m_Device, 2, 1u << 20);
    for (uint64 frameIndex = 0; frameIndex < 2u; ++frameIndex)
    {
        RenderGraph::RGFrame frame(m_Device, &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(frameIndex);
        h.rs.BeginWorldDrawFrame();
        h.StepFrame();
        h.rs.BuildWorldBatchKeys();
        if (h.rs.GetGPUScene()->IsDirty())
            h.rs.GetGPUScene()->FlushGPUBuffers();
        h.rs.ScheduleGpuSkinningAndRetarget(frame);
        h.rs.ScheduleViewCullingDispatches(frame, kDt);
        h.rs.ScheduleWorldBucketerDispatches(frame);
        frame.Execute();
        h.rs.Spine().OnFrameSubmittedRG(frame, frame.SubmissionToken());
        m_Device->WaitForIdle();
        builder->BeginArenaFrame(); // Reduces the frame that just completed.
    }

    EXPECT_EQ(h.Stats().SubmissionCount, kRenderers);
    EXPECT_EQ(h.Stats().RefusedRowCount, 0u);
    EXPECT_EQ(h.rs.GetGPUScene()->GetLiveInstanceCount(), kRenderers);
    const std::optional<uint64> records = MainViewDrawRecords(*builder, h.viewId);
    ASSERT_TRUE(records.has_value()) << "no reading of the main view: the count proves nothing";
    EXPECT_EQ(*records, kRenderers) << "a visible renderer got no draw record";
    EXPECT_EQ(builder->ReadScatterStats().tableMisses, 0u);
    Logger::Log::Flush();
    EXPECT_TRUE(lines.empty()) << lines.front();
}

namespace
{
// A model of one skinned triangle about y = 1.725 m on a skeleton of two joints: the hips at `hipsY`, the head at 1.6 m.
std::unique_ptr<ModelAsset> MakeHairOnTwoJoints(const GUID& guid, float hipsY, bool skinned = true)
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(2);
    const float jointY[2] = {hipsY, 1.6f};
    for (uint32 bone = 0; bone < 2; ++bone)
    {
        float* inverseBind = store.Get(skeletonId)->InverseBind.data() + bone * 16;
        std::fill(inverseBind, inverseBind + 16, 0.0f);
        inverseBind[0] = inverseBind[5] = inverseBind[10] = inverseBind[15] = 1.0f;
        inverseBind[13] = -jointY[bone];
    }
    Mesh hair{};
    hair.Name = "Hair";
    Vertex v0{}, v1{}, v2{};
    v0.Position[0] = -0.1f;
    v0.Position[1] = 1.65f;
    v1.Position[0] = 0.1f;
    v1.Position[1] = 1.65f;
    v2.Position[1] = 1.8f;
    v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
    hair.Vertices = {v0, v1, v2};
    hair.Indices = {0, 1, 2};
    hair.MinBounds[0] = -0.1f;
    hair.MinBounds[1] = 1.65f;
    hair.MaxBounds[0] = 0.1f;
    hair.MaxBounds[1] = 1.8f;
    hair.Skinned = skinned;
    hair.Joints0.assign(12, 1u);
    hair.Weights0.assign(12, 0.0f);
    for (uint32 i = 0; i < 3; ++i)
        hair.Weights0[i * 4] = 1.0f;
    auto model = std::make_unique<ModelAsset>(guid, std::filesystem::path("Synthetic://Hair"));
    Vector<Mesh> meshes;
    meshes.push_back(std::move(hair));
    model->SetMeshesForTest(std::move(meshes));
    model->SetSkeletonIdForTest(skeletonId);
    return model;
}
} // namespace

// A skinned part's row carries the pose reach that its model's registration wrote, and a reload of the model with
// another figure writes the new reach into the row. A reload that takes the weights away writes 0.
TEST_F(ExtractionFastPathTest, ASkinnedPartsRowCarriesItsPoseReachAcrossAReload)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const GUID modelGuid = FixedGuid(0x79);
    auto model = MakeHairOnTwoJoints(modelGuid, 1.0f);
    const auto handles = h.rs.GetMeshGPURegistry().RegisterModelMeshes(modelGuid, *model);
    ASSERT_EQ(handles.size(), 1u);
    ECS::Entity e = h.world->Create();
    e.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(handles[0]);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    e.Set(mr);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    const uint32 slot = SlotOf(h, e);
    ASSERT_NE(slot, 0xFFFFFFFFu);
    const float firstReach = h.rs.GetMeshGPURegistry().Find(handles[0])->poseReach;
    ASSERT_GT(firstReach, 0.0f) << "precondition: the skinned part has a reach";
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[slot].normalMatrixCol1.w, firstReach);

    auto lower = MakeHairOnTwoJoints(modelGuid, 0.0f);
    h.rs.GetMeshGPURegistry().ReloadModelMeshes(modelGuid, *lower);
    const float lowerReach = h.rs.GetMeshGPURegistry().Find(handles[0])->poseReach;
    ASSERT_GT(lowerReach, firstReach) << "precondition: the reload wrote the larger reach";
    h.StepFrame();
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[SlotOf(h, e)].normalMatrixCol1.w, lowerReach);

    h.rs.GetMeshGPURegistry().ReloadModelMeshes(modelGuid, *MakeHairOnTwoJoints(modelGuid, 0.0f, /*skinned=*/false));
    EXPECT_EQ(h.rs.GetMeshGPURegistry().Find(handles[0])->poseReach, 0.0f) << "a rigid part has no reach";
    h.StepFrame();
    EXPECT_EQ(h.rs.GetGPUScene()->GetInstances()[SlotOf(h, e)].normalMatrixCol1.w, 0.0f);
}

// A blend shape pass can register one submesh before its model. A part that draws the submesh, and one that draws a
// morphed copy of it, have a reach of 0 then. Both rows take the reach when the model registers.
TEST_F(ExtractionFastPathTest, APartDrawnBeforeItsModelRegistersTakesItsPoseReachThen)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    MeshGPURegistry& meshes = h.rs.GetMeshGPURegistry();
    const GUID modelGuid = FixedGuid(0x7E);
    const auto model = MakeHairOnTwoJoints(modelGuid, 1.0f);
    const MeshGPUHandle hair = meshes.RegisterSubmesh({modelGuid, 0}, model->GetMesh(0));
    Mesh moved = model->GetMesh(0);
    moved.Vertices[2].Position[1] = 1.79f;
    const MeshGPUHandle copy = meshes.RegisterMorphedSubmesh({FixedGuid(0x7D), 0}, moved, hair,
                                                             ComputeMeshContentHash(model->GetMesh(0)));
    ASSERT_NE(copy, hair);
    ECS::Entity e = h.SpawnRenderable(0.0f, 0.0f, 0.0f);
    h.world->GetComponentForWrite<MeshRenderer>(e.GetHandle())->meshGpuHandleId = static_cast<uint64>(hair);
    ECS::Entity morphed = h.SpawnRenderable(1.0f, 0.0f, 0.0f);
    h.world->GetComponentForWrite<MeshRenderer>(morphed.GetHandle())->meshGpuHandleId = static_cast<uint64>(copy);
    ASSERT_TRUE(h.PrimeToFastPath());
    const auto reachOfRow = [&h](ECS::Entity part)
    { return h.rs.GetGPUScene()->GetInstances()[SlotOf(h, part)].normalMatrixCol1.w; };
    ASSERT_EQ(reachOfRow(e), 0.0f) << "control: the submesh alone has no reach";
    ASSERT_EQ(reachOfRow(morphed), 0.0f) << "control: a copy reads the reach of its source";

    ASSERT_EQ(meshes.RegisterModelMeshes(modelGuid, *model), std::vector<MeshGPUHandle>{hair});
    const float reach = meshes.Find(hair)->poseReach;
    ASSERT_GT(reach, 0.0f) << "control: the model gives the reach";
    h.StepFrame();
    EXPECT_EQ(reachOfRow(e), reach);
    EXPECT_EQ(reachOfRow(morphed), reach);
}

// A skinned part that moves on a fast frame keeps its pose reach: the moved row takes the word from its previous row.
TEST_F(ExtractionFastPathTest, AMovedSkinnedPartKeepsItsPoseReachOnAFastFrame)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true));
    const GUID modelGuid = FixedGuid(0x7D);
    auto model = MakeHairOnTwoJoints(modelGuid, 1.0f);
    const auto handles = h.rs.GetMeshGPURegistry().RegisterModelMeshes(modelGuid, *model);
    ASSERT_EQ(handles.size(), 1u);
    ECS::Entity e = h.world->Create();
    e.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(handles[0]);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    e.Set(mr);
    h.world->ProcessCommands();
    ASSERT_TRUE(h.PrimeToFastPath());
    const float reach = h.rs.GetMeshGPURegistry().Find(handles[0])->poseReach;
    ASSERT_GT(reach, 0.0f) << "precondition: the skinned part has a reach";

    e.Set(MakeTransformAt(3.0f, 0.0f, 0.0f));
    h.StepFrame();
    ASSERT_EQ(h.Stats().FastFrame, 1u) << "precondition: the move takes the fast path";
    const GPUInstance& row = h.rs.GetGPUScene()->GetInstances()[SlotOf(h, e)];
    ASSERT_FLOAT_EQ(row.transform.Data()[12], 3.0f) << "precondition: the row moved";
    EXPECT_EQ(row.normalMatrixCol1.w, reach);
}
