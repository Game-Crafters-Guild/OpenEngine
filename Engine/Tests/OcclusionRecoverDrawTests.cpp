// The color passes of an occlusion-culled view draw both slices of the frame: slice A, the instances that the
// last frame saw, and slice B, the instances that the phase-B cull recovered. A pass that draws only slice A
// leaves a hole for each recovered instance in the frame after a camera turn.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/HzbCullingStrategy.h"
#include "Rendering/Core/IndirectSlotStats.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"

#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"

#include <array>
#include <filesystem>
#include <memory>
#include <string_view>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

namespace
{

using SlicePhase = GPUDrawStreamBuilder::SlicePhase;

constexpr uint32_t kTargetSize = 64u;
constexpr uint64_t kWorldId = 11u;
constexpr float kQuadDepth = 0.5f;
// A color variant compiles on the first frame that draws it and publishes at a later frame begin.
constexpr int kMaxFrames = 16;

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 65536) {}
};

TextureDesc TargetDesc(TextureFormat format, TextureUsage usage)
{
    TextureDesc desc{};
    desc.width = kTargetSize;
    desc.height = kTargetSize;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(usage | TextureUsage::ShaderResource);
    return desc;
}

Mesh MakeQuad()
{
    Mesh mesh{};
    mesh.Name = "OcclusionRecover.Quad";
    for (const auto& [x, y] : {std::pair{-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f}})
    {
        Vertex& vertex = mesh.Vertices.emplace_back();
        vertex.Position[0] = x;
        vertex.Position[1] = y;
        vertex.Position[2] = kQuadDepth;
        vertex.Normal[2] = -1.0f;
    }
    mesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
    for (int axis = 0; axis < 3; ++axis)
    {
        mesh.MinBounds[axis] = mesh.Vertices[0].Position[axis];
        mesh.MaxBounds[axis] = mesh.Vertices[2].Position[axis];
    }
    return mesh;
}

// The indirect draws of the passes with one name, by slice.
struct SliceDraws
{
    uint32_t A = 0;
    uint32_t B = 0;
};

SliceDraws DrawsOf(const IndirectSlotStats::Frame& frame, std::string_view pass)
{
    SliceDraws draws;
    for (const IndirectSlotStats::Pass& row : frame.passes)
    {
        if (row.pass == pass)
            (row.phase == static_cast<uint8_t>(SlicePhase::B) ? draws.B : draws.A) += row.draws;
    }
    return draws;
}

// Declares the view's cull, both scatters and one color pass over one quad, until a frame issues the quad's draw
// of slice A. With `glass` the quad is transmissive and the color pass is the glass pass, else it is the world
// pass. `draws` gets that frame's draws of the color pass.
void DrawQuad(IDevice* device, bool glass, bool occlusionCulled, SliceDraws& draws)
{
    const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
    const std::filesystem::path cacheRoot =
        std::filesystem::temp_directory_path() / ("ge_occlusion_recover_" + GUID::Generate().ToString());
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    MaterialBuildContext context{};
    context.AdapterShaderDir = shaderDir;
    context.CacheRoot = cacheRoot / "Shaders";
    context.IncludeDirs = {shaderDir};
    rs.Materials().SetMaterialBuildContext(context);

    MaterialDocument document{};
    document.materialName = "OcclusionRecover.Quad";
    document.lightingModel = "StandardPBR";
    document.surfaceShader = "Surfaces/standard_pbr.glsl";
    document.doubleSided = true;
    document.properties["enableTransmission"] = glass;
    const Material* material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), document);
    ASSERT_NE(material, nullptr);
    const Mesh quad = MakeQuad();
    const MeshGPUHandle mesh = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, quad);
    const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(mesh);
    ASSERT_NE(entry, nullptr);

    const CameraId cameraId = rs.Views().AllocateCamera("OcclusionRecover.Camera");
    CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj = Mathematics::Matrix4x4::Identity();
    camera.viewProj = Mathematics::Matrix4x4::Identity();
    rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("OcclusionRecover.View", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());
    rs.Views().SetViewWorldId(viewId, kWorldId);
    if (occlusionCulled)
        rs.Views().SetViewCullingStrategy(viewId, std::make_shared<HzbCullingStrategy>());

    const uint32_t materialIndex = material->GetGpuSceneMaterialIndex();
    GPUInstance instance{};
    instance.transform = Mathematics::Matrix4x4::Identity();
    instance.prevTransform = Mathematics::Matrix4x4::Identity();
    instance.renderLayerMask = 1u;
    instance.meshIndex = entry->gpuMeshIndex;
    instance.materialIndex = materialIndex;
    instance.flags = DepthClassInstanceFlagBits(rs.Materials().GetMaterialDepthClass(materialIndex)) |
                     (PackWorldKey16(kWorldId) << 16);
    instance.boundingCenter = Mathematics::Vector3(0.0f, 0.0f, kQuadDepth);
    instance.boundingRadius = 1.5f;
    const std::array<WorldSubmissionRecord, 1> submissions{
        {{viewId, mesh, material, rs.GetGPUScene()->AddInstance(instance), RenderLayerMask::Default(), 0u}}};

    IndirectSlotStats& slots = rs.GetDrawStreamBuilder()->IndirectSlots();
    slots.StartCounting();
    FramePools pools(device);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    for (int frameIndex = 0; frameIndex < kMaxFrames && draws.A == 0u; ++frameIndex)
    {
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        rs.BeginWorldDrawFrame();
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        rs.SubmitWorldSubmissions(submissions);
        rs.BuildWorldBatchKeys();
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();
        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = frame.ImportPersistentTexture(
            "OcclusionRecover.Color", TargetDesc(TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget));
        targets.Depth = frame.ImportPersistentTexture(
            "OcclusionRecover.Depth", TargetDesc(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil));

        rs.ScheduleGpuSkinningAndRetarget(frame);
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        rs.ScheduleWorldBucketerDispatches(frame);
        ASSERT_TRUE(rs.AddWorldDepthPrepassForView(frame, viewId, targets.Depth, 0.0f).IsValid());
        ASSERT_EQ(rs.ScheduleWorldOcclusionRecoverScatterForView(frame, viewId), occlusionCulled);
        const auto colorPass = rs.AddWorldPassForView(frame, viewId, targets, MaterialKeyword::Instanced,
                                                      glass ? RenderServices::WorldPassDrawScope::TransmissiveOnly
                                                            : RenderServices::WorldPassDrawScope::All);
        ASSERT_TRUE(colorPass.Pass.IsValid());
        frame.MarkOutput(colorPass.EffectiveColor);
        frame.Execute();
        device->WaitForIdle();
        // The start of an app frame ends the one before it, so its tally is the reading.
        rs.BeginWorldDrawFrame();
        draws = DrawsOf(slots.Read(), glass ? "color-transmissive" : "color");
    }
    rs.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(cacheRoot, ec);
}

} // namespace

// The world pass draws the opaque scene and the glass pass draws the glass. No later pass draws a recovered
// instance that its pass leaves out.
TEST(OcclusionRecoverDraw, EachColorPassDrawsTheRecoveredSliceOfAnOcclusionCulledView)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    for (const bool glass : {false, true})
    {
        SCOPED_TRACE(glass ? "the glass pass" : "the world pass");
        SliceDraws occlusionView;
        ASSERT_NO_FATAL_FAILURE(DrawQuad(device.get(), glass, /*occlusionCulled=*/true, occlusionView));
        SliceDraws frustumView;
        ASSERT_NO_FATAL_FAILURE(DrawQuad(device.get(), glass, /*occlusionCulled=*/false, frustumView));

        ASSERT_EQ(occlusionView.A, 1u) << "the quad did not draw, so its slices cannot be judged";
        EXPECT_EQ(occlusionView.B, 1u) << "the pass must also draw what the phase-B cull recovered";
        ASSERT_EQ(frustumView.A, 1u);
        EXPECT_EQ(frustumView.B, 0u) << "a view without occlusion culling has no recovered slice";
    }
    device->Shutdown();
}
