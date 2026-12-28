// Pins that the world, forward command, and depth passes bind only the vertex
// streams each draw's pipeline layout declares, using CollectOptionalStreamBinds
// for optional streams and deduplicating consecutive binds across all 14 slots.
// Also pins that the compatibility depth and colour passes do not ask for the GPU scatter.

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "ScopedCompatShaderProfile.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "Tests/ScopedEnvVar.h"

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
#include "RecordingVulkanDevice.h"
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

namespace
{

constexpr uint32_t kTargetDimension = 32u;
constexpr uint64_t kWorldId = 19u;
constexpr int kMaxWarmFrames = 12;

BufferHandle MakeTestBufferHandle(uint32_t rawIndex)
{
    return BufferHandle(rawIndex, 1u);
}

template <class Binds>
concept CanViewOptionalStreams = requires(Binds&& binds) { std::forward<Binds>(binds).View(); };

// View() of a temporary does not compile; View() of a named object does.
static_assert(CanViewOptionalStreams<const OptionalStreamBinds&> && CanViewOptionalStreams<OptionalStreamBinds&>);
static_assert(!CanViewOptionalStreams<OptionalStreamBinds> && !CanViewOptionalStreams<OptionalStreamBinds&&> &&
              !CanViewOptionalStreams<const OptionalStreamBinds&&>);

// Verifies that CollectOptionalStreamBinds returns only the tangent, color and
// UV1..7 streams enabled in `drawVertexFlags`, never core or skinning streams.
TEST(WorldPassStreamBindTests, CollectOptionalStreamBindsMatchesDeclaredOptionalFlags)
{
    MeshGPUEntryBindings bindings{};
    bindings.coreVB = MakeTestBufferHandle(1u);
    bindings.tangentVB = MakeTestBufferHandle(2u);
    bindings.colorVB = MakeTestBufferHandle(3u);
    bindings.uv1VB = MakeTestBufferHandle(4u);
    bindings.jointsVB = MakeTestBufferHandle(5u);
    bindings.weightsVB = MakeTestBufferHandle(6u);
    bindings.joints1VB = MakeTestBufferHandle(7u);
    bindings.weights1VB = MakeTestBufferHandle(8u);
    for (uint32_t extraIndex = 0; extraIndex < bindings.extraUvVB.size(); ++extraIndex)
        bindings.extraUvVB[extraIndex] = MakeTestBufferHandle(9u + extraIndex);

    const VertexAttributeFlags allStreamsWithoutColor =
        VertexAttributeFlags::StandardMeshWithTangent | VertexAttributeFlags::HasUV1 |
        VertexAttributeFlags::Skinned8 | VertexAttributeFlags::HasUV2 | VertexAttributeFlags::HasUV3 |
        VertexAttributeFlags::HasUV4 | VertexAttributeFlags::HasUV5 | VertexAttributeFlags::HasUV6 |
        VertexAttributeFlags::HasUV7;
    const OptionalStreamBinds withoutColor = CollectOptionalStreamBinds(allStreamsWithoutColor, bindings);
    ASSERT_EQ(withoutColor.Count, 8u);
    EXPECT_EQ(withoutColor.Items[0].Slot, VertexBinding::Tangent);
    EXPECT_EQ(withoutColor.Items[0].Buffer, bindings.tangentVB);
    EXPECT_EQ(withoutColor.Items[1].Slot, VertexBinding::UV1);
    EXPECT_EQ(withoutColor.Items[1].Buffer, bindings.uv1VB);
    for (uint32_t extraIndex = 0; extraIndex < bindings.extraUvVB.size(); ++extraIndex)
    {
        EXPECT_EQ(withoutColor.Items[2u + extraIndex].Slot, VertexBinding::UV2 + extraIndex);
        EXPECT_EQ(withoutColor.Items[2u + extraIndex].Buffer, bindings.extraUvVB[extraIndex]);
    }

    const OptionalStreamBinds withColor =
        CollectOptionalStreamBinds(allStreamsWithoutColor | VertexAttributeFlags::HasColor, bindings);
    ASSERT_EQ(withColor.Count, 9u);
    EXPECT_EQ(withColor.Items[1].Slot, VertexBinding::Color);
    EXPECT_EQ(withColor.Items[1].Buffer, bindings.colorVB);

    const OptionalStreamBinds skinningOnly =
        CollectOptionalStreamBinds(VertexAttributeFlags::StandardMesh | VertexAttributeFlags::Skinned8, bindings);
    EXPECT_EQ(skinningOnly.Count, 0u);
}

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN

using GameEngine::Tests::FrameRecordLog;
using GameEngine::Tests::RecordingVulkanDevice;

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;

    explicit FramePools(IDevice* device)
        : Persistent(device)
        , Transient(device)
        , Ring(device, 2, 65536)
    {
    }
};

TextureDesc MakeTargetDesc(TextureFormat format, uint32_t usage)
{
    TextureDesc desc{};
    desc.width = kTargetDimension;
    desc.height = kTargetDimension;
    desc.depth = 1u;
    desc.mipLevels = 1u;
    desc.arrayLayers = 1u;
    desc.sampleCount = 1u;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = usage;
    return desc;
}

// One triangle carrying all optional streams (core, tangent, color, UV1,
// UV2..UV7) and optionally 8-bone skinning (joints/weights + joints1/weights1).
Mesh MakeAllStreamTriangleMesh(bool skinned = true)
{
    Mesh mesh{};
    mesh.Name = skinned ? "AllStreamTriangle" : "AllStreamUnskinnedTriangle";
    const std::array<Vector3, 3> positions = {
        Vector3(-0.8f, -0.8f, 0.5f),
        Vector3(0.8f, -0.8f, 0.5f),
        Vector3(0.0f, 0.8f, 0.5f),
    };
    for (uint32_t vertexIndex = 0; vertexIndex < 3u; ++vertexIndex)
    {
        Vertex vertex{};
        vertex.Position[0] = positions[vertexIndex].x;
        vertex.Position[1] = positions[vertexIndex].y;
        vertex.Position[2] = positions[vertexIndex].z;
        vertex.Normal[2] = -1.0f;
        vertex.TexCoords[0] = 0.5f * static_cast<float>(vertexIndex);
        vertex.TexCoords[1] = vertexIndex == 2u ? 1.0f : 0.0f;
        vertex.Tangent[0] = 1.0f;
        vertex.Tangent[3] = 1.0f;
        mesh.Vertices.push_back(vertex);

        mesh.Color0.insert(mesh.Color0.end(), {1.0f, 0.5f, 0.25f, 1.0f});
        mesh.TexCoords1.insert(mesh.TexCoords1.end(), {0.25f, 0.75f});
        if (skinned)
        {
            mesh.Joints0.insert(mesh.Joints0.end(), {0u, 0u, 0u, 0u});
            mesh.Weights0.insert(mesh.Weights0.end(), {1.0f, 0.0f, 0.0f, 0.0f});
            mesh.Joints1.insert(mesh.Joints1.end(), {0u, 0u, 0u, 0u});
            mesh.Weights1.insert(mesh.Weights1.end(), {0.0f, 0.0f, 0.0f, 0.0f});
        }
    }
    mesh.Skinned = skinned;
    mesh.ExtraTexCoords.resize(6u);
    for (size_t uvSet = 0; uvSet < mesh.ExtraTexCoords.size(); ++uvSet)
        mesh.ExtraTexCoords[uvSet] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f};
    mesh.Indices = {0u, 1u, 2u};
    mesh.MinBounds[0] = -0.8f;
    mesh.MinBounds[1] = -0.8f;
    mesh.MinBounds[2] = 0.5f;
    mesh.MaxBounds[0] = 0.8f;
    mesh.MaxBounds[1] = 0.8f;
    mesh.MaxBounds[2] = 0.5f;
    return mesh;
}

MaterialDocument MakeStandardDocument(const char* name, bool ignoreVertexColor, float roughness,
                                      bool doubleSided = true,
                                      MaterialAlphaMode alphaMode = MaterialAlphaMode::Opaque)
{
    MaterialDocument document{};
    document.materialName = name;
    document.lightingModel = "StandardPBR";
    document.surfaceShader = "Surfaces/standard_pbr.glsl";
    document.alphaMode = alphaMode;
    document.doubleSided = doubleSided;
    document.ignoreVertexColor = ignoreVertexColor;
    document.properties["roughness"] = roughness;
    return document;
}

uint32_t AddMeshInstance(RenderServices& services, const MeshGPUEntry& entry, const Material& material)
{
    GPUInstance instance{};
    instance.transform = Matrix4x4::Identity();
    instance.prevTransform = Matrix4x4::Identity();
    instance.normalMatrixCol0 = Vector3(1.0f, 0.0f, 0.0f);
    instance.normalMatrixCol1 = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    instance.normalMatrixCol2 = Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    instance.renderLayerMask = 1u;
    instance.meshIndex = entry.gpuMeshIndex;
    instance.materialIndex = material.GetGpuSceneMaterialIndex();
    instance.flags = DepthClassInstanceFlagBits(
                         services.Materials().GetMaterialDepthClass(material.GetGpuSceneMaterialIndex())) |
                     (PackWorldKey16(kWorldId) << 16);
    instance.boundingCenter = Vector3(0.0f, 0.0f, 0.5f);
    instance.boundingRadius = 1.5f;
    return services.GetGPUScene()->AddInstance(instance);
}

void ExpectAllStreamBinds(const FrameRecordLog& log, const MeshGPUEntryBindings& bindings,
                          bool expectColorBound, uint32_t expectedBindCount)
{
    EXPECT_EQ(log.CountBinding(VertexBinding::Core, bindings.coreVB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Tangent, bindings.tangentVB), expectedBindCount);
    EXPECT_EQ(log.CountSlot(VertexBinding::Color), expectColorBound ? expectedBindCount : 0u);
    if (expectColorBound)
        EXPECT_EQ(log.CountBinding(VertexBinding::Color, bindings.colorVB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::UV1, bindings.uv1VB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Joints, bindings.jointsVB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Weights, bindings.weightsVB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Joints1, bindings.joints1VB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Weights1, bindings.weights1VB), expectedBindCount);
    for (uint32_t extraIndex = 0; extraIndex < bindings.extraUvVB.size(); ++extraIndex)
    {
        EXPECT_EQ(log.CountBinding(VertexBinding::UV2 + extraIndex, bindings.extraUvVB[extraIndex]),
                  expectedBindCount)
            << "extra UV slot " << (VertexBinding::UV2 + extraIndex);
    }
    EXPECT_EQ(log.CountIndexBind(bindings.indexBuffer), expectedBindCount);
}

void ExpectDepthStreamBinds(const FrameRecordLog& log, const MeshGPUEntryBindings& bindings,
                            bool expectColorBound, bool expectSkinned8Bound, uint32_t expectedBindCount)
{
    EXPECT_EQ(log.CountBinding(VertexBinding::Core, bindings.coreVB), expectedBindCount);
    EXPECT_EQ(log.CountSlot(VertexBinding::Tangent), 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Color), expectColorBound ? expectedBindCount : 0u);
    if (expectColorBound)
        EXPECT_EQ(log.CountBinding(VertexBinding::Color, bindings.colorVB), expectedBindCount);
    EXPECT_EQ(log.CountSlot(VertexBinding::UV1), 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Joints), expectSkinned8Bound ? expectedBindCount : 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Weights), expectSkinned8Bound ? expectedBindCount : 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Joints1), expectSkinned8Bound ? expectedBindCount : 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Weights1), expectSkinned8Bound ? expectedBindCount : 0u);
    if (expectSkinned8Bound)
    {
        EXPECT_EQ(log.CountBinding(VertexBinding::Joints, bindings.jointsVB), expectedBindCount);
        EXPECT_EQ(log.CountBinding(VertexBinding::Weights, bindings.weightsVB), expectedBindCount);
        EXPECT_EQ(log.CountBinding(VertexBinding::Joints1, bindings.joints1VB), expectedBindCount);
        EXPECT_EQ(log.CountBinding(VertexBinding::Weights1, bindings.weights1VB), expectedBindCount);
    }
    for (uint32_t extraIndex = 0; extraIndex < bindings.extraUvVB.size(); ++extraIndex)
    {
        EXPECT_EQ(log.CountSlot(VertexBinding::UV2 + extraIndex), 0u)
            << "extra UV slot " << (VertexBinding::UV2 + extraIndex);
    }
    EXPECT_EQ(log.CountIndexBind(bindings.indexBuffer), expectedBindCount);
}

struct WorldPassHarness
{
    RecordingVulkanDevice Device;
    RenderServices Services;
    ViewId View{};
    MeshGPUHandle MeshHandle{};
    const MeshGPUEntry* MeshEntry = nullptr;
    MeshGPUEntryBindings MeshBindings{};
    std::filesystem::path CacheRoot;
    bool DeviceInitialized = false;
    bool ServicesInitialized = false;

    WorldPassHarness() = default;
    WorldPassHarness(const WorldPassHarness&) = delete;
    WorldPassHarness& operator=(const WorldPassHarness&) = delete;
    ~WorldPassHarness() { Shutdown(); }

    bool Initialize()
    {
        const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
        if (!std::filesystem::exists(shaderDir / "Adapters"))
            return false;

        DeviceDesc desc{};
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableSwapchain = false;
        desc.enableDebugLayer = false;
        desc.enableDynamicRendering = true;
        if (!Device.Initialize(desc))
            return false;
        DeviceInitialized = true;
        if (!Services.Initialize(&Device))
            return false;
        ServicesInitialized = true;

        CacheRoot = std::filesystem::temp_directory_path() /
                    ("ge_world_pass_stream_binds_" + GUID::Generate().ToString());
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = CacheRoot / "Shaders";
        context.IncludeDirs = {shaderDir};
        Services.Materials().SetMaterialBuildContext(context);

        const Mesh fullMesh = MakeAllStreamTriangleMesh();
        MeshHandle = Services.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, fullMesh);
        MeshEntry = Services.GetMeshGPURegistry().Find(MeshHandle);
        if (MeshEntry == nullptr || !Services.GetMeshGPURegistry().TryGetDrawableBindings(*MeshEntry, MeshBindings))
            return false;
        if (!MeshBindings.coreVB.IsValid() || !MeshBindings.tangentVB.IsValid() || !MeshBindings.colorVB.IsValid() ||
            !MeshBindings.uv1VB.IsValid() || !MeshBindings.jointsVB.IsValid() || !MeshBindings.weightsVB.IsValid() ||
            !MeshBindings.joints1VB.IsValid() || !MeshBindings.weights1VB.IsValid())
            return false;
        for (const BufferHandle& extraUv : MeshBindings.extraUvVB)
            if (!extraUv.IsValid())
                return false;

        const CameraId cameraId = Services.Views().AllocateCamera("WorldPassStreamBind.Camera");
        CameraData camera{};
        camera.view = Matrix4x4::Identity();
        camera.proj = Matrix4x4::Identity();
        camera.viewProj = Matrix4x4::Identity();
        Services.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
        View = Services.Views().AllocateView("WorldPassStreamBind.View", cameraId);
        Services.Views().SetViewRenderLayerMask(View, RenderLayerMask::Default());
        Services.Views().SetViewWorldId(View, kWorldId);
        ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearColorValue.a = 1.0f;
        clear.clearDepth = true;
        clear.clearDepthValue = ReverseZ::kClearFar;
        Services.Views().SetViewTargets(View, 0, 0, 0, clear);
        return true;
    }

    void Shutdown()
    {
        if (ServicesInitialized)
        {
            Services.Shutdown();
            ServicesInitialized = false;
        }
        if (DeviceInitialized)
        {
            Device.WaitForIdle();
            Device.Shutdown();
            DeviceInitialized = false;
        }
        if (!CacheRoot.empty())
        {
            std::error_code removeError;
            std::filesystem::remove_all(CacheRoot, removeError);
            CacheRoot.clear();
        }
    }
};

// Draws entity submissions through AddWorldPassForView until every expected
// draw executes in one settled frame, leaving Device.Log with that frame's binds.
bool RunEntityWorldPassUntilSettled(WorldPassHarness& harness,
                                    std::span<const WorldSubmissionRecord> submissions,
                                    uint32_t expectedDraws,
                                    RenderServices::WorldPassDrawScope scope = RenderServices::WorldPassDrawScope::All)
{
    FramePools pools(&harness.Device);
    RenderGraph::RGFrame frame(&harness.Device, &pools.Persistent, &pools.Transient, &pools.Ring);
    for (int frameIndex = 0; frameIndex < kMaxWarmFrames; ++frameIndex)
    {
        harness.Device.Log.Clear();
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        harness.Services.BeginWorldDrawFrame();
        harness.Services.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        harness.Services.GetSkinPaletteAtlas().BeginFrame(harness.Services.GetPerFrameWritePool(), 2u);
        harness.Services.SubmitWorldSubmissions(submissions);
        harness.Services.BuildWorldBatchKeys();
        harness.Services.Materials().FinalizeFrameBuffers();
        if (harness.Services.GetGPUScene()->IsDirty())
            harness.Services.GetGPUScene()->FlushGPUBuffers();

        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "WorldStreamBind.Color",
            MakeTargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget)));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "WorldStreamBind.Depth",
            MakeTargetDesc(TextureFormat::D32_FLOAT,
                           static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)));

        harness.Services.ScheduleGpuSkinningAndRetarget(frame);
        harness.Services.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        harness.Services.ScheduleWorldBucketerDispatches(frame);
        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto worldPass =
            harness.Services.AddWorldPassForView(frame, harness.View, targets, MaterialKeyword::None, scope);
        if (!worldPass.Pass.IsValid())
            return false;
        frame.MarkOutput(worldPass.EffectiveColor);
        frame.Execute();
        harness.Device.WaitForIdle();

        if (harness.Device.Log.DrawCalls >= expectedDraws)
            return true;
    }
    return false;
}

// Draws mesh-backed contributor commands through either AddWorldPassForView or
// AddForwardCommandPassForView until all commands execute in one settled frame.
bool RunForwardCommandsUntilSettled(WorldPassHarness& harness, std::span<const DrawCommand> commands,
                                    bool useStandaloneForwardPass)
{
    FramePools pools(&harness.Device);
    RenderGraph::RGFrame frame(&harness.Device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const uint32_t expectedDraws = static_cast<uint32_t>(commands.size());
    for (int frameIndex = 0; frameIndex < kMaxWarmFrames; ++frameIndex)
    {
        harness.Device.Log.Clear();
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        harness.Services.BeginWorldDrawFrame();
        harness.Services.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        harness.Services.GetSkinPaletteAtlas().BeginFrame(harness.Services.GetPerFrameWritePool(), 2u);
        harness.Services.BuildWorldBatchKeys();
        harness.Services.Materials().FinalizeFrameBuffers();

        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "ForwardStreamBind.Color",
            MakeTargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget)));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "ForwardStreamBind.Depth",
            MakeTargetDesc(TextureFormat::D32_FLOAT,
                           static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)));

        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        if (useStandaloneForwardPass)
        {
            const RenderGraph::RGPass pass = harness.Services.AddForwardCommandPassForView(
                frame, harness.View, targets, MaterialKeyword::None, commands, {}, "ForwardStreamBind");
            if (!pass.IsValid())
                return false;
            frame.MarkOutput(color);
        }
        else
        {
            for (const DrawCommand& command : commands)
                harness.Services.EmitForwardCommand(harness.View, command, ForwardDrawDepth::ColourPass);
            const auto worldPass = harness.Services.AddWorldPassForView(frame, harness.View, targets);
            if (!worldPass.Pass.IsValid())
                return false;
            frame.MarkOutput(worldPass.EffectiveColor);
        }
        frame.Execute();
        harness.Device.WaitForIdle();

        if (harness.Device.Log.DrawCalls >= expectedDraws)
            return true;
    }
    return false;
}

// Draws entity submissions through AddWorldDepthPrepassForView (DepthDrawRecorder)
// until every expected draw executes in one settled frame.
bool RunEntityDepthPrepassUntilSettled(WorldPassHarness& harness,
                                       std::span<const WorldSubmissionRecord> submissions,
                                       uint32_t expectedDraws)
{
    FramePools pools(&harness.Device);
    RenderGraph::RGFrame frame(&harness.Device, &pools.Persistent, &pools.Transient, &pools.Ring);
    for (int frameIndex = 0; frameIndex < kMaxWarmFrames; ++frameIndex)
    {
        harness.Device.Log.Clear();
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        harness.Services.BeginWorldDrawFrame();
        harness.Services.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        harness.Services.GetSkinPaletteAtlas().BeginFrame(harness.Services.GetPerFrameWritePool(), 2u);
        harness.Services.SubmitWorldSubmissions(submissions);
        harness.Services.BuildWorldBatchKeys();
        harness.Services.Materials().FinalizeFrameBuffers();
        if (harness.Services.GetGPUScene()->IsDirty())
            harness.Services.GetGPUScene()->FlushGPUBuffers();

        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "DepthStreamBind.Depth",
            MakeTargetDesc(TextureFormat::D32_FLOAT,
                           static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)));

        harness.Services.ScheduleGpuSkinningAndRetarget(frame);
        harness.Services.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        harness.Services.ScheduleWorldBucketerDispatches(frame);
        const RenderGraph::RGPass prepass =
            harness.Services.AddWorldDepthPrepassForView(frame, harness.View, depth, ReverseZ::kClearFar);
        if (!prepass.IsValid())
            return false;
        frame.MarkOutput(depth);
        frame.Execute();
        harness.Device.WaitForIdle();

        if (harness.Device.Log.DrawCalls >= expectedDraws)
            return true;
    }
    return false;
}

TEST(WorldPassStreamBindTests, EntityPassSkipsUnreadColorAndDeduplicatesAllSlots)
{
    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_FALSE(harness.Services.GetProfile().IsCompat()) << "native GPU-driven world pass expected";

    Material* ignoreColorA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("IgnoreColorA", /*ignoreVertexColor=*/true, 0.4f, /*doubleSided=*/true));
    Material* ignoreColorB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("IgnoreColorB", /*ignoreVertexColor=*/true, 0.8f, /*doubleSided=*/false));
    Material* readColor = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("ReadColor", /*ignoreVertexColor=*/false, 0.5f, /*doubleSided=*/true));
    ASSERT_NE(ignoreColorA, nullptr);
    ASSERT_NE(ignoreColorB, nullptr);
    ASSERT_NE(readColor, nullptr);

    const uint32_t instanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *ignoreColorA);
    const uint32_t instanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *ignoreColorB);
    const std::array<WorldSubmissionRecord, 2> ignoreSubmissions = {{
        {harness.View, harness.MeshHandle, ignoreColorA, instanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, ignoreColorB, instanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityWorldPassUntilSettled(harness, ignoreSubmissions, /*expectedDraws=*/2u));
    ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                         /*expectedBindCount=*/1u);

    const uint32_t instanceRead = AddMeshInstance(harness.Services, *harness.MeshEntry, *readColor);
    const std::array<WorldSubmissionRecord, 1> readSubmissions = {{
        {harness.View, harness.MeshHandle, readColor, instanceRead, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityWorldPassUntilSettled(harness, readSubmissions, /*expectedDraws=*/1u));
    ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/true,
                         /*expectedBindCount=*/1u);
}

TEST(WorldPassStreamBindTests, CompatEntityPassSkipsUnreadColorAndDeduplicatesAllSlots)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar forceCompat("GE_FORCE_COMPAT", "1");
    TestSupport::ScopedCompatShaderProfile compatShaders;

    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_TRUE(harness.Services.GetProfile().IsCompat());

    Material* ignoreColorA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("CompatIgnoreColorA", /*ignoreVertexColor=*/true, 0.3f));
    Material* ignoreColorB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("CompatIgnoreColorB", /*ignoreVertexColor=*/true, 0.7f));
    ASSERT_NE(ignoreColorA, nullptr);
    ASSERT_NE(ignoreColorB, nullptr);

    const uint32_t instanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *ignoreColorA);
    const uint32_t instanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *ignoreColorB);
    const std::array<WorldSubmissionRecord, 2> ignoreSubmissions = {{
        {harness.View, harness.MeshHandle, ignoreColorA, instanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, ignoreColorB, instanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityWorldPassUntilSettled(harness, ignoreSubmissions, /*expectedDraws=*/2u));
    ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                         /*expectedBindCount=*/1u);
}

TEST(WorldPassStreamBindTests, ContributorAndForwardCommandPassesSkipUnreadColorAndDeduplicateAllSlots)
{
    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";

    Material* ignoreColorA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("ContribIgnoreColorA", /*ignoreVertexColor=*/true, 0.25f));
    Material* ignoreColorB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("ContribIgnoreColorB", /*ignoreVertexColor=*/true, 0.75f));
    Material* readColor = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("ContribReadColor", /*ignoreVertexColor=*/false, 0.5f));
    ASSERT_NE(ignoreColorA, nullptr);
    ASSERT_NE(ignoreColorB, nullptr);
    ASSERT_NE(readColor, nullptr);

    DrawCommand drawIgnoreA{};
    drawIgnoreA.Material = ignoreColorA;
    drawIgnoreA.Geometry.Mesh = harness.MeshHandle;
    drawIgnoreA.InstanceCount = 1u;

    DrawCommand drawIgnoreB{};
    drawIgnoreB.Material = ignoreColorB;
    drawIgnoreB.Geometry.Mesh = harness.MeshHandle;
    drawIgnoreB.InstanceCount = 1u;

    DrawCommand drawReadColor{};
    drawReadColor.Material = readColor;
    drawReadColor.Geometry.Mesh = harness.MeshHandle;
    drawReadColor.InstanceCount = 1u;

    const std::array<DrawCommand, 2> ignoreCommands = {{drawIgnoreA, drawIgnoreB}};
    const std::array<DrawCommand, 1> readCommands = {{drawReadColor}};

    for (const bool standaloneForwardPass : {false, true})
    {
        SCOPED_TRACE(standaloneForwardPass ? "AddForwardCommandPassForView" : "AddWorldPassForView.Contributor");
        ASSERT_TRUE(RunForwardCommandsUntilSettled(harness, ignoreCommands, standaloneForwardPass));
        ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                             /*expectedBindCount=*/1u);

        ASSERT_TRUE(RunForwardCommandsUntilSettled(harness, readCommands, standaloneForwardPass));
        ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/true,
                             /*expectedBindCount=*/1u);
    }
}

TEST(WorldPassStreamBindTests, InternedContributorPipelineBindsCommandVertexFlags)
{
    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";

    Material* ignoreColor = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("InternedIgnoreColor", /*ignoreVertexColor=*/true, 0.4f));
    Material* readColor = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("InternedReadColor", /*ignoreVertexColor=*/false, 0.5f));
    ASSERT_NE(ignoreColor, nullptr);
    ASSERT_NE(readColor, nullptr);

    const VertexAttributeFlags colorFlags =
        BoundStreamVertexFlags(*harness.MeshEntry, harness.MeshBindings, /*ignoreVertexColor=*/false);
    ASSERT_TRUE(HasFlag(colorFlags, VertexAttributeFlags::HasColor));
    const GraphicsPipelineId internedColorPipe =
        readColor->GetGraphicsPipelineIdForFlags(colorFlags, &harness.Device);
    ASSERT_TRUE(internedColorPipe.IsValid());

    DrawCommand internedDraw{};
    internedDraw.Material = ignoreColor;
    internedDraw.Geometry.Mesh = harness.MeshHandle;
    internedDraw.InternedPipeline = internedColorPipe;
    internedDraw.PipelineMeta = readColor->GetShaderMeta().get();
    internedDraw.VertexFlags = colorFlags;
    internedDraw.InstanceCount = 1u;
    const std::array<DrawCommand, 1> commands = {{internedDraw}};

    for (const bool standaloneForwardPass : {false, true})
    {
        SCOPED_TRACE(standaloneForwardPass ? "AddForwardCommandPassForView" : "AddWorldPassForView.Contributor");
        ASSERT_TRUE(RunForwardCommandsUntilSettled(harness, commands, standaloneForwardPass));
        ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/true,
                             /*expectedBindCount=*/1u);
    }
}

TEST(WorldPassStreamBindTests, DepthPrepassSkipsUnreadStreamsAndDeduplicatesAllSlots)
{
    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_FALSE(harness.Services.GetProfile().IsCompat()) << "native GPU-driven depth prepass expected";

    Material* opaqueA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("DepthOpaqueA", /*ignoreVertexColor=*/true, 0.3f, /*doubleSided=*/true));
    Material* opaqueB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("DepthOpaqueB", /*ignoreVertexColor=*/false, 0.7f, /*doubleSided=*/false));
    Material* maskReadColorA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("DepthMaskReadA", /*ignoreVertexColor=*/false, 0.4f, /*doubleSided=*/true,
                             MaterialAlphaMode::Mask));
    Material* maskReadColorB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("DepthMaskReadB", /*ignoreVertexColor=*/false, 0.8f, /*doubleSided=*/false,
                             MaterialAlphaMode::Mask));
    ASSERT_NE(opaqueA, nullptr);
    ASSERT_NE(opaqueB, nullptr);
    ASSERT_NE(maskReadColorA, nullptr);
    ASSERT_NE(maskReadColorB, nullptr);

    const uint32_t opaqueInstanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaqueA);
    const uint32_t opaqueInstanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaqueB);
    const std::array<WorldSubmissionRecord, 2> opaqueSubmissions = {{
        {harness.View, harness.MeshHandle, opaqueA, opaqueInstanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, opaqueB, opaqueInstanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, opaqueSubmissions, /*expectedDraws=*/2u));
    ExpectDepthStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                           /*expectSkinned8Bound=*/true, /*expectedBindCount=*/1u);

    const uint32_t maskInstanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *maskReadColorA);
    const uint32_t maskInstanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *maskReadColorB);
    const std::array<WorldSubmissionRecord, 2> maskSubmissions = {{
        {harness.View, harness.MeshHandle, maskReadColorA, maskInstanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, maskReadColorB, maskInstanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, maskSubmissions, /*expectedDraws=*/2u));
    ExpectDepthStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/true,
                           /*expectSkinned8Bound=*/true, /*expectedBindCount=*/1u);

    const Mesh unskinnedMesh = MakeAllStreamTriangleMesh(/*skinned=*/false);
    const MeshGPUHandle unskinnedHandle =
        harness.Services.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, unskinnedMesh);
    const MeshGPUEntry* unskinnedEntry = harness.Services.GetMeshGPURegistry().Find(unskinnedHandle);
    ASSERT_NE(unskinnedEntry, nullptr);
    MeshGPUEntryBindings unskinnedBindings{};
    ASSERT_TRUE(harness.Services.GetMeshGPURegistry().TryGetDrawableBindings(*unskinnedEntry, unskinnedBindings));
    const uint32_t unskinnedInstanceA = AddMeshInstance(harness.Services, *unskinnedEntry, *opaqueA);
    const uint32_t unskinnedInstanceB = AddMeshInstance(harness.Services, *unskinnedEntry, *opaqueB);
    const std::array<WorldSubmissionRecord, 2> unskinnedSubmissions = {{
        {harness.View, unskinnedHandle, opaqueA, unskinnedInstanceA, RenderLayerMask::Default(), 0u},
        {harness.View, unskinnedHandle, opaqueB, unskinnedInstanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, unskinnedSubmissions, /*expectedDraws=*/2u));
    ExpectDepthStreamBinds(harness.Device.Log, unskinnedBindings, /*expectColorBound=*/false,
                           /*expectSkinned8Bound=*/false, /*expectedBindCount=*/1u);
}

TEST(WorldPassStreamBindTests, CompatDepthPrepassSkipsUnreadStreamsAndDeduplicatesAllSlots)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar forceCompat("GE_FORCE_COMPAT", "1");
    TestSupport::ScopedCompatShaderProfile compatShaders;

    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_TRUE(harness.Services.GetProfile().IsCompat());

    Material* opaqueA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("CompatDepthOpaqueA", /*ignoreVertexColor=*/true, 0.3f, /*doubleSided=*/true));
    Material* opaqueB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("CompatDepthOpaqueB", /*ignoreVertexColor=*/false, 0.7f, /*doubleSided=*/false));
    ASSERT_NE(opaqueA, nullptr);
    ASSERT_NE(opaqueB, nullptr);

    const uint32_t instanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaqueA);
    const uint32_t instanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaqueB);
    const std::array<WorldSubmissionRecord, 2> opaqueSubmissions = {{
        {harness.View, harness.MeshHandle, opaqueA, instanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, opaqueB, instanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, opaqueSubmissions, /*expectedDraws=*/2u));
    ExpectDepthStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                           /*expectSkinned8Bound=*/true, /*expectedBindCount=*/1u);
}

// The compatibility profile draws from the CPU instance lists and never runs the GPU scatter, and a
// WebGPU pack holds no scatter package. A batch the depth pass skips (here a Blend material) must not
// ask for the scatter pipeline: on the web each ask is two failed shader lookups, each frame.
TEST(WorldPassStreamBindTests, CompatDepthPrepassSkippedBatchDoesNotAskForTheScatterPipeline)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar forceCompat("GE_FORCE_COMPAT", "1");
    TestSupport::ScopedCompatShaderProfile compatShaders;

    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_TRUE(harness.Services.GetProfile().IsCompat());
    Rendering::GPUDrawStreamBuilder* streams = harness.Services.GetDrawStreamBuilder();
    ASSERT_NE(streams, nullptr);

    Material* opaque = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("CompatScatterOpaque", /*ignoreVertexColor=*/true, 0.3f));
    Material* blend = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("CompatScatterBlend", /*ignoreVertexColor=*/true, 0.6f,
                                               /*doubleSided=*/true, MaterialAlphaMode::Blend));
    ASSERT_NE(opaque, nullptr);
    ASSERT_NE(blend, nullptr);

    const uint32_t opaqueInstance = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaque);
    const uint32_t blendInstance = AddMeshInstance(harness.Services, *harness.MeshEntry, *blend);
    const std::array<WorldSubmissionRecord, 2> submissions = {{
        {harness.View, harness.MeshHandle, opaque, opaqueInstance, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, blend, blendInstance, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, submissions, /*expectedDraws=*/1u));
    EXPECT_EQ(harness.Device.Log.DrawCalls, 1u) << "the depth pass draws the opaque batch and skips the Blend one";
    EXPECT_FALSE(streams->IntrospectScatter().PipelineReady)
        << "a skipped batch on the compatibility profile asked for the scatter pipeline";
}

// True when the recent diagnostics hold a colour pass skip of `material` for `reason`.
bool HasColourSkipDiagnostic(const RenderServices& services, const char* reason, const Material& material)
{
    const uint32_t materialIndex = material.GetGpuSceneMaterialIndex();
    const std::vector<RenderServices::MeshDrawDiagnostic> diagnostics = services.GetRecentMeshDrawDiagnostics();
    return std::ranges::any_of(diagnostics, [&](const RenderServices::MeshDrawDiagnostic& diagnostic)
                               {
                                   return diagnostic.pass == "color" && diagnostic.reason == reason &&
                                          diagnostic.materialIndex == materialIndex;
                               });
}

// The colour pass twin of the depth test above: a batch that the scope filter of an opaque colour pass
// skips must not ask for the scatter pipeline on the compatibility profile. The opaque pass walks every key
// only while it draws the unsorted blends, so the view holds one. The transmissive pass walks only its span.
TEST(WorldPassStreamBindTests, CompatColourPassScopeSkippedBatchDoesNotAskForTheScatterPipeline)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar forceCompat("GE_FORCE_COMPAT", "1");
    TestSupport::ScopedCompatShaderProfile compatShaders;

    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_TRUE(harness.Services.GetProfile().IsCompat());
    Rendering::GPUDrawStreamBuilder* streams = harness.Services.GetDrawStreamBuilder();
    ASSERT_NE(streams, nullptr);

    Material* opaque = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("CompatScopeOpaque", /*ignoreVertexColor=*/true, 0.3f));
    MaterialDocument glassDocument = MakeStandardDocument("CompatScopeGlass", /*ignoreVertexColor=*/true, 0.1f);
    glassDocument.properties["enableTransmission"] = true;
    Material* glass = harness.Services.Materials().RegisterMaterialFromDocument(GUID::Generate(), glassDocument);
    Material* blend = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("CompatScopeBlend", /*ignoreVertexColor=*/true, 0.6f,
                                               /*doubleSided=*/true, MaterialAlphaMode::Blend));
    ASSERT_NE(opaque, nullptr);
    ASSERT_NE(glass, nullptr);
    ASSERT_NE(blend, nullptr);
    ASSERT_TRUE(HasKeyword(glass->GetVariantKey().materialKeywords, MaterialKeyword::Transmission));
    ASSERT_TRUE(IsOrderDependentBlendMaterial(*blend));

    const uint32_t opaqueInstance = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaque);
    const uint32_t glassInstance = AddMeshInstance(harness.Services, *harness.MeshEntry, *glass);
    const uint32_t blendInstance = AddMeshInstance(harness.Services, *harness.MeshEntry, *blend);
    const std::array<WorldSubmissionRecord, 3> submissions = {{
        {harness.View, harness.MeshHandle, opaque, opaqueInstance, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, glass, glassInstance, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, blend, blendInstance, RenderLayerMask::Default(), 0u},
    }};

    ASSERT_TRUE(RunEntityWorldPassUntilSettled(harness, submissions, /*expectedDraws=*/2u,
                                               RenderServices::WorldPassDrawScope::OpaqueOnly));
    EXPECT_TRUE(HasColourSkipDiagnostic(harness.Services, "scope-opaque-filter", *glass))
        << "the opaque colour pass did not reach its skip of the glass batch";
    EXPECT_FALSE(streams->IntrospectScatter().PipelineReady)
        << "the glass batch that the opaque colour pass skips asked for the scatter pipeline";

    const std::array<WorldSubmissionRecord, 1> opaqueSubmission = {{submissions[0]}};
    ASSERT_TRUE(RunEntityWorldPassUntilSettled(harness, opaqueSubmission, /*expectedDraws=*/0u,
                                               RenderServices::WorldPassDrawScope::TransmissiveOnly));
    EXPECT_FALSE(streams->IntrospectScatter().PipelineReady)
        << "the transmissive colour pass of a view with no glass asked for the scatter pipeline";
}

#endif

} // namespace
