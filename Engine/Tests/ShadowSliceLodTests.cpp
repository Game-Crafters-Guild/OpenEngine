// The level parameters a shadow view submits, read back from executed frames of the GPU-driven path:
// one two-level caster, a camera at its LOD0, a sun and a point light. Cascades and point faces select
// with the policy's shadow bias, so the caster detail moves their level and not the camera's.
#include <gtest/gtest.h>
#include "../Modules/Rendering/Tests/ScopedEnvVar.h"
#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/VectorOps.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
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
#include <cmath>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

namespace
{
constexpr uint64_t kWorldId = 23u;
constexpr uint32_t kCascades = 4u;
constexpr uint32_t kFramesPerArm = 4u;
// The chain leaves LOD0 below this coverage. The camera sees the caster at about 0.6, so it draws
// LOD0; a quarter of that, 0.15, is LOD1.
constexpr float kLod0Coverage = 0.3f;
constexpr float kQuarterDetail = 0.25f;

using LevelCounts = std::array<uint32_t, GPUDrawStreamBuilder::kStatsLevelCount>;

// A 2 m box at the origin whose LOD1 is two of its twelve triangles.
Mesh MakeTwoLevelBox()
{
    Mesh mesh{};
    mesh.Name = "ShadowSliceLodBox";
    for (int corner = 0; corner < 8; ++corner)
    {
        Vertex vertex{};
        vertex.Position[0] = (corner & 1) ? 1.0f : -1.0f;
        vertex.Position[1] = ((corner >> 1) & 1) ? 2.0f : 0.0f;
        vertex.Position[2] = ((corner >> 2) & 1) ? 1.0f : -1.0f;
        vertex.Normal[1] = 1.0f;
        mesh.Vertices.push_back(vertex);
    }
    const uint32_t faces[6][4] = {{0, 2, 3, 1}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 4, 6, 2}, {1, 3, 7, 5}};
    for (const auto& face : faces)
        for (const uint32_t index : {face[0], face[1], face[2], face[0], face[2], face[3]})
            mesh.Indices.push_back(index);
    mesh.MinBounds[0] = -1.0f;
    mesh.MinBounds[1] = 0.0f;
    mesh.MinBounds[2] = -1.0f;
    mesh.MaxBounds[0] = 1.0f;
    mesh.MaxBounds[1] = 2.0f;
    mesh.MaxBounds[2] = 1.0f;
    mesh.AuthoredLODs = true;
    mesh.ExtraLODs.push_back(Vector<uint32>(mesh.Indices.begin(), mesh.Indices.begin() + 6));
    mesh.ExtraLODCoverage.push_back(kLod0Coverage);
    return mesh;
}

CameraData LookCamera(const Mathematics::Vector3& position, const Mathematics::Vector3& target)
{
    CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(position, target, Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(0.9f, 16.0f / 9.0f, 0.5f, 400.0f);
    camera.viewProj = camera.proj * camera.view;
    camera.cameraPos.x = position.x;
    camera.cameraPos.y = position.y;
    camera.cameraPos.z = position.z;
    return camera;
}

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 65536) {}
};

// The level counts of one arm's newest completed frame, by kind of slice.
struct ArmCounts
{
    LevelCounts Camera{};
    std::vector<LevelCounts> Cascades;
    std::vector<uint8_t> CascadeIndices; // the cascade of each entry of Cascades
    std::vector<LevelCounts> PointFaces;
};

uint32_t Total(const LevelCounts& counts)
{
    uint32_t total = 0u;
    for (const uint32_t count : counts)
        total += count;
    return total;
}

// Adds the per-slice statistics of `view` to `arm`, sorted into the camera slice, the cascades and
// the point faces that drew the caster. A kept shadow map registers no slice on a frame it reuses,
// so an arm collects every frame's reading. The scene holds no area or spot light.
void CollectArm(const GPUDrawStreamBuilder& builder, ViewId view, ArmCounts& arm)
{
    const std::vector<GPUDrawStreamBuilder::ShadowArcSliceStat>& slices = builder.GetShadowArcStats();
    const std::span<const GPUDrawStreamBuilder::ScatterSliceLevelStats> levels = builder.GetShadowArcLevelStats();
    // A reading from before the stats variant was built has no level counts.
    if (levels.size() != slices.size())
        return;
    for (size_t index = 0; index < slices.size(); ++index)
    {
        const GPUDrawStreamBuilder::ShadowArcSliceStat& slice = slices[index];
        const LevelCounts& instancesPerLevel = levels[index].instancesPerLevel;
        if (slice.viewId != static_cast<uint32_t>(view) || slice.phase != 0u || Total(instancesPerLevel) == 0u)
            continue;
        if (slice.cascadeIndex == GPUDrawStreamBuilder::kCascadeIndexNone)
            arm.Camera = instancesPerLevel;
        else if (slice.cascadeIndex < kCascades)
        {
            arm.Cascades.push_back(instancesPerLevel);
            arm.CascadeIndices.push_back(slice.cascadeIndex);
        }
        else
            arm.PointFaces.push_back(instancesPerLevel);
    }
}

// What a run changes from the renderer's defaults. CascadeHalfExtents replaces the half extent of
// each cascade's cached fit after the frame's culling and before its slices read it, so the
// cascades differ in texel size; the fit's matrices stay as the renderer made them.
struct SceneOptions
{
    std::optional<float> DensityBudget;
    std::optional<std::array<float, kCascades>> CascadeHalfExtents;
};

class ShadowSliceScene
{
  public:
    ShadowSliceScene(IDevice* device, SceneOptions options) : m_Device(device), m_Options(options) {}

    // Draws kFramesPerArm frames at full caster detail, then kFramesPerArm at a quarter, and collects
    // each arm's counts. A frame's counts are read during the next frame, after the GPU completed it.
    void Run(ArmCounts& fullDetail, ArmCounts& quarterDetail)
    {
        const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(shaderDir)) << shaderDir.string();
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(m_Device));
        if (m_Options.DensityBudget)
            rs.GetViewLodPolicy().SetDensityBudget(*m_Options.DensityBudget);
        auto& feature = rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig config{};
        config.NumCascades = kCascades;
        ASSERT_TRUE(feature.Initialize(m_Device, config));

        const std::filesystem::path cacheRoot =
            std::filesystem::temp_directory_path() / ("ge_shadow_slice_lod_" + GUID::Generate().ToString());
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = cacheRoot / "Shaders";
        context.IncludeDirs = {shaderDir};
        rs.Materials().SetMaterialBuildContext(context);
        MaterialDocument doc{};
        doc.materialName = "ShadowSliceLodOpaque";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.alphaMode = MaterialAlphaMode::Opaque;
        Material* material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
        ASSERT_NE(material, nullptr);

        const CameraId cameraId = rs.Views().AllocateCamera("ShadowSliceLod.Camera");
        const ViewId view = rs.Views().AllocateView("ShadowSliceLod.View", cameraId);
        rs.Views().SetViewRenderLayerMask(view, RenderLayerMask::Default());
        rs.Views().SetViewWorldId(view, kWorldId);
        ViewClearConfig clear{};
        clear.clearDepth = true;
        rs.Views().SetViewTargets(view, 0, 0, 0, clear);

        const Mesh mesh = MakeTwoLevelBox();
        const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
        const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(handle);
        ASSERT_NE(entry, nullptr);
        GPUInstance instance{};
        instance.transform = Mathematics::Matrix4x4::Identity();
        instance.prevTransform = instance.transform;
        instance.normalMatrixCol0 = Mathematics::Vector3(1.0f, 0.0f, 0.0f);
        instance.normalMatrixCol1 = Mathematics::Vector4(0.0f, 1.0f, 0.0f, 0.0f);
        instance.normalMatrixCol2 = Mathematics::Vector4(0.0f, 0.0f, 1.0f, 0.0f);
        instance.renderLayerMask = 1u;
        instance.meshIndex = entry->gpuMeshIndex;
        instance.materialIndex = material->GetGpuSceneMaterialIndex();
        instance.flags = DepthClassInstanceFlagBits(rs.Materials().GetMaterialDepthClass(instance.materialIndex)) |
                         1u | (PackWorldKey16(kWorldId) << 16);
        instance.boundingCenter = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
        instance.boundingRadius = Mathematics::Vector3(1.0f, 1.0f, 1.0f).Length();
        const uint32_t instanceIndex = rs.GetGPUScene()->AddInstance(instance);
        const WorldSubmissionRecord submission{view,     handle, material, instanceIndex, RenderLayerMask::Default(),
                                               kSubmissionFlagCastShadows};

        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.directionWS[0] = 0.35f;
        sun.directionWS[1] = -0.65f;
        sun.directionWS[2] = 0.45f;
        sun.cascadeCount = kCascades;
        // The point light sees the caster at about the camera's coverage: radius 1.73 m at 3 m.
        ExtractedLight lamp{};
        lamp.type = GameEngine::Components::LightType::Point;
        lamp.castsShadows = 1;
        lamp.positionWS = Mathematics::WorldPosition{0.0, 1.0, 3.0};
        lamp.range = 12.0f;
        // The caster's sphere has radius 1.73 m and the eye is 6 m from its center: coverage about 0.6.
        const CameraData camera = ::GameEngine::Tests::TestCameraWithEye(
            LookCamera(Mathematics::Vector3{0.0f, 1.0f, -6.0f}, Mathematics::Vector3{0.0f, 1.0f, 0.0f}));
        rs.Views().SetCameraData(cameraId, camera, {0.5f, 400.0f});

        FramePools pools(m_Device);
        RenderGraph::RGFrame frame(m_Device, &pools.Persistent, &pools.Transient, &pools.Ring);
        for (uint64_t frameIndex = 0; frameIndex <= 2u * kFramesPerArm; ++frameIndex)
        {
            if (frameIndex == kFramesPerArm)
                rs.GetViewLodPolicy().SetShadowCasterDetail(kQuarterDetail);
            frame.BeginFrame(frameIndex);
            rs.BeginWorldDrawFrame();
            rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
            rs.SubmitLight(kWorldId, sun);
            rs.SubmitLight(kWorldId, lamp);
            rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&submission, 1));
            rs.BuildWorldBatchKeys();
            rs.Materials().FinalizeFrameBuffers();
            if (rs.GetGPUScene()->IsDirty())
                rs.GetGPUScene()->FlushGPUBuffers();
            rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
            OverrideCascadeHalfExtents(feature, view);
            rs.ScheduleWorldBucketerDispatches(frame);
            // The bucketer read back the previous frame, which the previous iteration waited for.
            if (frameIndex > 0u)
                CollectArm(*rs.GetDrawStreamBuilder(), view, frameIndex - 1u < kFramesPerArm ? fullDetail : quarterDetail);
            feature.FitViewCascades(rs, view, kWorldId, camera, sun, ShadowMapRenderFeature::DirectionalShadowSettings{});
            frame.Execute();
            // The statistics slot of a frame is read only after the frame reports its submission.
            rs.GetDrawStreamBuilder()->OnFrameSubmitted(frame, frame.SubmissionToken());
            m_Device->WaitForIdle();
        }
        ASSERT_TRUE(rs.GetDrawStreamBuilder()->IsScatterStatsActive()) << "the level counts need GE_SCATTER_STATS";
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(cacheRoot, ec);
    }

  private:
    void OverrideCascadeHalfExtents(ShadowMapRenderFeature& feature, ViewId view) const
    {
        const CascadeFrameData* fit = feature.GetCachedFrameData(view);
        if (!m_Options.CascadeHalfExtents || fit == nullptr)
            return;
        CascadeFrameData changed = *fit;
        for (uint32_t c = 0; c < kCascades; ++c)
            changed.OrthoHalfExtent[c] = (*m_Options.CascadeHalfExtents)[c];
        feature.CacheFrameData(view, changed);
    }

    IDevice* m_Device = nullptr;
    SceneOptions m_Options;
};

} // namespace

// The camera draws LOD0 at both caster details. At full detail every shadow slice draws LOD0 as the
// camera does; at a quarter, every cascade and point face that draws the caster draws LOD1.
TEST(ShadowSliceLod, TheShadowSlicesSelectWithTheCasterDetailAndTheCameraDoesNot)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar stats("GE_SCATTER_STATS", "1");
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    ArmCounts full;
    ArmCounts quarter;
    ASSERT_NO_FATAL_FAILURE(ShadowSliceScene(device.get(), {}).Run(full, quarter));

    const LevelCounts lod0{1u, 0u, 0u, 0u};
    const LevelCounts lod1{0u, 1u, 0u, 0u};
    EXPECT_EQ(full.Camera, lod0);
    EXPECT_EQ(quarter.Camera, lod0) << "the caster detail must not move the camera's level";
    ASSERT_FALSE(full.Cascades.empty()) << "no cascade drew the caster at full detail";
    ASSERT_FALSE(quarter.Cascades.empty()) << "no cascade drew the caster at a quarter";
    ASSERT_FALSE(full.PointFaces.empty()) << "no point face drew the caster at full detail";
    ASSERT_FALSE(quarter.PointFaces.empty()) << "no point face drew the caster at a quarter";
    for (const LevelCounts& cascade : full.Cascades)
        EXPECT_EQ(cascade, lod0) << "a cascade at full detail";
    for (const LevelCounts& cascade : quarter.Cascades)
        EXPECT_EQ(cascade, lod1) << "a cascade at a quarter";
    for (const LevelCounts& face : full.PointFaces)
        EXPECT_EQ(face, lod0) << "a point face at full detail";
    for (const LevelCounts& face : quarter.PointFaces)
        EXPECT_EQ(face, lod1) << "a point face at a quarter";
}

// The texel budget reaches each real cascade slice with its own texel size: cascades 1 and up whose
// texels are too coarse for the 12-triangle LOD0 at 0.25 triangles per texel draw LOD1, a cascade
// with fine texels keeps LOD0, and cascade 0 keeps the camera's level whatever its texels.
TEST(ShadowSliceLod, EachFarCascadeTakesTheLevelItsOwnTexelsAllow)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar stats("GE_SCATTER_STATS", "1");
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr float kDensityBudget = 0.25f;
    constexpr float kCoarse = 1000.0f;
    constexpr float kFine = 10.0f;
    const std::array<float, kCascades> halfExtents{kCoarse, kCoarse, kFine, kCoarse};
    ArmCounts full;
    ArmCounts quarter;
    ASSERT_NO_FATAL_FAILURE(ShadowSliceScene(device.get(), {kDensityBudget, halfExtents}).Run(full, quarter));

    const LevelCounts lod0{1u, 0u, 0u, 0u};
    const LevelCounts lod1{0u, 1u, 0u, 0u};
    const float casterRadius = Mathematics::Vector3(1.0f, 1.0f, 1.0f).Length();
    const float lod0TexelsNeeded = std::sqrt(12.0f / (Mathematics::Pi * kDensityBudget));
    const uint32_t resolution = CascadedShadowConfig{}.Resolution;
    EXPECT_EQ(full.Camera, lod0);
    std::array<bool, kCascades> seen{};
    for (size_t entry = 0; entry < full.Cascades.size(); ++entry)
    {
        const uint8_t cascade = full.CascadeIndices[entry];
        seen[cascade] = true;
        const float texel = ShadowMapRenderFeature::WorldPerTexel(halfExtents[cascade], resolution);
        const bool lod0Fits = casterRadius / texel >= lod0TexelsNeeded;
        const LevelCounts expected = cascade == 0u || lod0Fits ? lod0 : lod1;
        EXPECT_EQ(full.Cascades[entry], expected) << "cascade " << int(cascade) << ", texel " << texel << " m";
    }
    for (uint32_t cascade = 0; cascade < kCascades; ++cascade)
        EXPECT_TRUE(seen[cascade]) << "cascade " << cascade << " drew no caster";
}
