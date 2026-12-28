#pragma once

// The extraction fast-path test environment, shared by ExtractionFastPathTests.cpp (the gate) and
// ExtractionFastPathMicrobenchmark.cpp (the opt-in measurement): a device-backed RenderServices,
// a world that has the transform feed only with `fastPath` (the primary-world shape), one matching view, one
// registered mesh and material. Fixed GUIDs keep digests comparable across harness instances.

#include <functional>
#include <gtest/gtest.h>

#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "ECSModules/Rendering/Systems/SkinningUploadSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"

#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Transform.h"

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h" // Mesh/Vertex for registry fixtures
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "SharedHeadlessDevice.h"
#include "TestCameraEye.h"

#include <memory>
#include <span>

namespace GameEngine::Testing::ExtractionFastPath
{
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::ECS;
using namespace GameEngine::Components;

inline constexpr float32 kDt = 1.0f / 60.0f;

inline GUID FixedGuid(uint8 tag)
{
    uint8 bytes[16] = {tag, 0x5A, 0x2B, tag, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, tag};
    return GUID::FromBytes(bytes);
}

inline Transform MakeTransformAt(float x, float y, float z)
{
    return Transform::FromTRS(Mathematics::WorldPosition{x, y, z}, Mathematics::Quaternion{},
                              Mathematics::Vector3{1.0f, 1.0f, 1.0f});
}

inline void SetIdentityMatrix(float* m)
{
    for (int i = 0; i < 16; ++i)
        m[i] = 0.0f;
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

inline CameraData MakeIdentityCamera()
{
    CameraData data{};
    data.view = Mathematics::Matrix4x4::Identity();
    data.proj = Mathematics::Matrix4x4::Identity();
    data.viewProj = Mathematics::Matrix4x4::Identity();
    return data;
}

// The near and culling range of MakeIdentityCamera().
inline constexpr CameraRanges kIdentityCameraRanges{0.1f, 1000.0f};

struct ExtractionHarness
{
    RenderServices rs;
    std::unique_ptr<World> world;
    TransformHierarchySystem hierarchy;
    std::unique_ptr<RenderExtractionSystem> extraction;
    MeshGPUHandle meshHandle;
    GUID materialGuid;
    Material* material = nullptr;
    ViewId viewId{};
    CameraId cameraId{};
    uint64 worldId = 0;

    // `pool` becomes the world's job system: extraction forks its parallel
    // lanes on it (null keeps every lane inline, as thumbnail worlds run).
    // Without `fastPath` the world has no transform feed, as a thumbnail world, so every frame takes the full lane.
    // A nonzero `instanceRowLimit` starts the GPU scene again with that limit, before any mesh registers.
    bool Initialize(Rendering::IDevice* device, bool fastPath,
                    JobSystem::WorkStealingThreadPool* pool = nullptr, uint32 instanceRowLimit = 0u)
    {
        if (!rs.Initialize(device))
            return false;
        if (instanceRowLimit != 0u)
        {
            rs.GetGPUScene()->Shutdown();
            if (!rs.GetGPUScene()->Initialize(instanceRowLimit, GPUScene::kMaxMeshRows))
                return false;
        }

        world = std::make_unique<World>(pool);
        worldId = world->GetWorldId();
        if (fastPath)
            world->EnableComponentDirtyFeed(GetComponentTypeId<WorldTransform>());

        Mesh mesh{};
        mesh.Name = "FastPathTriangle";
        Vertex v0{}, v1{}, v2{};
        v0.Position[1] = 1.0f;
        v1.Position[0] = -1.0f;
        v1.Position[1] = -1.0f;
        v2.Position[0] = 1.0f;
        v2.Position[1] = -1.0f;
        v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
        mesh.Vertices = {v0, v1, v2};
        mesh.Indices = {0, 1, 2};
        meshHandle = rs.GetMeshGPURegistry().RegisterSubmesh({FixedGuid(0x11), 0}, mesh);

        materialGuid = FixedGuid(0x22);
        MaterialDocument doc{};
        doc.materialName = "FastPathMaterial";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "surfaces/standard_surface.glsl";
        material = rs.Materials().Registry().Register(materialGuid, doc);
        if (!material)
            return false;
        Material::TestFactory::SetGraphicsPipelineId(*material, Rendering::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(*material, 0u);

        cameraId = rs.Views().AllocateCamera("FastPathCamera");
        rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityCamera()), kIdentityCameraRanges);
        viewId = rs.Views().AllocateView("FastPathView", cameraId);
        rs.Views().SetViewWorldId(viewId, worldId);
        rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());

        extraction = std::make_unique<RenderExtractionSystem>(&rs);
        return true;
    }

    ~ExtractionHarness()
    {
        extraction.reset();
        if (world)
            world.reset();
        rs.Shutdown();
    }

    ECS::Entity SpawnRenderable(float x, float y, float z)
    {
        ECS::Entity e = world->Create();
        e.Set(MakeTransformAt(x, y, z));
        MeshRenderer mr{};
        mr.meshGpuHandleId = static_cast<uint64>(meshHandle);
        mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
        mr.materialAssetGuid.Set(materialGuid);
        e.Set(mr);
        world->ProcessCommands();
        return e;
    }

    // `animation` runs where the animation systems run: before the extraction. A test
    // that needs the frame boundary calls rs.BeginWorldDrawFrame() before the step.
    void StepFrame(const std::function<void()>& animation = {})
    {
        if (animation)
            animation();
        world->ProcessCommands();
        hierarchy.Update(*world, kDt);
        extraction->Update(*world, kDt);
        world->SwapComponentDirtyFeed();
    }

    const RenderExtractionStats& Stats() const
    {
        return extraction->GetStats();
    }

    // Runs full frames until the fast path engages; fails the calling test
    // if it never does.
    bool PrimeToFastPath(int maxFrames = 6)
    {
        for (int i = 0; i < maxFrames; ++i)
        {
            StepFrame();
            if (Stats().FastFrame != 0)
                return true;
        }
        return false;
    }
};

// The start of the palettes of one frame, as RenderingLoop does it before the systems.
inline void BeginPaletteFrame(ExtractionHarness& h, uint32 frame)
{
    PerFrameWritePool& pool = h.rs.GetPerFrameWritePool();
    pool.BeginFrame(frame);
    h.rs.GetSkinPaletteAtlas().BeginFrame(pool, SkeletonStore::Instance().GetLivePaletteBoneCount());
    SkeletonStore::Instance().RollPaletteOffsets();
    h.rs.GetGPUAnimationDataStore().BeginFrame(frame);
}

// The palettes of a frame in which no system poses a runtime. A runtime in `gpuPosed` takes the GPU route in this
// frame, so the CPU upload skips it.
inline void RunPaletteProducers(ExtractionHarness& h, SkinningUploadSystem& upload, uint32 frame,
                                std::span<const uint32> gpuPosed = {})
{
    BeginPaletteFrame(h, frame);
    for (const uint32 runtimeId : gpuPosed)
        h.rs.GetGPUAnimationDataStore().MarkGPUHandled(runtimeId);
    upload.Update(*h.world, kDt);
    h.rs.GetSkinPaletteAtlas().EndFrame();
}

// A skeleton of one joint, and a runtime of it whose palette sits at `offsetBones` as the producers leave it.
struct PosedRuntime
{
    uint32 SkeletonId = 0;
    uint32 RuntimeId = 0;
};
inline PosedRuntime MakePosedRuntime(uint32 offsetBones)
{
    auto& skStore = SkeletonStore::Instance();
    PosedRuntime posed;
    posed.SkeletonId = skStore.CreateSkeleton(1);
    posed.RuntimeId = skStore.CreateRuntime(posed.SkeletonId);
    auto* runtime = skStore.GetRuntime(posed.RuntimeId);
    runtime->CompactSkinMatrices.Write().resize(12, 0.0f);
    runtime->SetAtlasPaletteOffset(offsetBones);
    return posed;
}

// Makes `part` a skinned renderer of `runtimeId` with a playing clip.
inline void PlaySkeleton(ECS::Entity& part, uint32 skeletonId, uint32 runtimeId)
{
    SkinnedMeshRenderer smr{};
    smr.skeletonId = skeletonId;
    part.Set(smr);
    SkeletonRef skelRef{};
    skelRef.skeletonId = skeletonId;
    skelRef.runtimeId = runtimeId;
    part.Set(skelRef);
    AnimatorRef anim{};
    anim.ClipIndex = 1;
    part.Set(anim);
}

// A skinned renderer of `runtimeId` with a playing clip.
inline ECS::Entity SpawnAnimatedPart(ExtractionHarness& h, float x, uint32 skeletonId, uint32 runtimeId)
{
    ECS::Entity part = h.SpawnRenderable(x, 0.0f, 0.0f);
    PlaySkeleton(part, skeletonId, runtimeId);
    h.world->ProcessCommands();
    return part;
}

// A renderer of the harness mesh and material.
inline MeshRenderer HarnessRenderer(const ExtractionHarness& h)
{
    MeshRenderer mr{};
    mr.meshGpuHandleId = static_cast<uint64>(h.meshHandle);
    mr.RenderLayers = GameEngine::Rendering::RenderLayerMask::Default();
    mr.materialAssetGuid.Set(h.materialGuid);
    return mr;
}

// A registered material whose pipeline is still compiling: a record that draws it is pending (E8). The pipeline
// publish (MaterialSystem::ApplyPendingPipelinePublishes) writes only the pipeline id, as SetGraphicsPipelineId does.
inline Material* RegisterMaterialWithoutPipeline(ExtractionHarness& h, const GUID& guid)
{
    MaterialDocument doc{};
    doc.materialName = "CompilingMaterial";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    Material* material = h.rs.Materials().Registry().Register(guid, doc);
    if (material)
        Material::TestFactory::SetGpuSceneMaterialIndex(*material, 1u);
    return material;
}

// The records a pass prepared: every gathered record on a full pass, the changed and retried ones on a delta pass.
inline uint32 RecordsWalked(const ExtractionHarness& h)
{
    return h.Stats().DeltaFrame != 0u ? h.Stats().DeltaPreparedCount : h.Stats().RecordCount;
}

// The harness's GPUScene for the release hook production registers on the
// engine world (RenderWorldHooks): a destroyed renderable frees its slot.
inline GPUScene* g_ReleaseScene = nullptr;
inline void ReleaseHarnessSlot(MeshGPUData& meshGpu)
{
    if (g_ReleaseScene && meshGpu.instanceIndex != 0xFFFFFFFFu)
        g_ReleaseScene->RemoveInstance(meshGpu.instanceIndex);
    meshGpu.instanceIndex = 0xFFFFFFFFu;
}

// One triangle `height` meters high.
inline Mesh TriangleMesh(float height)
{
    Mesh mesh{};
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = height;
    v1.Position[0] = -1.0f;
    v2.Position[0] = 1.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    return mesh;
}

// Gives every particle material without a pipeline the stand-in pipeline and GPUScene slot of the harness's own
// material: this harness compiles no shaders.
inline void StandInParticlePipelines(ExtractionHarness& h)
{
    h.rs.Materials().Registry().ForEachMutable(
        [](const GUID&, Material& material)
        {
            if (material.GetGraphicsPipelineId().IsValid())
                return;
            Material::TestFactory::SetGraphicsPipelineId(material, Rendering::GraphicsPipelineId{1u});
            Material::TestFactory::SetGpuSceneMaterialIndex(material, 1u);
        });
}

// The tests assert on extraction, not on the device: they share the executable's device.
class ExtractionFastPathTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    Rendering::IDevice* m_Device = nullptr;
};

// The tests drive the device's frame loop (BeginFrame, Present): a device of their own, because the
// frame slot and its fence stay on a shared device after the test.
class ExtractionFrameLoopTest : public ::testing::Test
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

    std::unique_ptr<Rendering::IDevice> m_Device;
};
} // namespace GameEngine::Testing::ExtractionFastPath
