// A skinned quad with a modifier that adds the instance's x translation, drawn through the world path and
// ViewMotionVectors::Declare. Each frame moves bone 1 and the transform by a fixed step, so each frame the
// producer draws writes the same vector; under the identity camera .r is half the x step in NDC.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/Pipeline/PreviousSkinPoses.h"
#include "Engine/Rendering/Pipeline/ViewMotionVectors.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Vector2.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"

#include "FramePools.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"
#include "TestTempDir.h"

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using GameEngine::Mathematics::Vector2;
using GameEngine::Engine::Renderer::Pipeline::ViewDeclare;
using GameEngine::Engine::Renderer::Pipeline::ViewMotionVectors;

namespace
{

constexpr uint32_t kTargetSize = 64u;
constexpr uint64_t kWorldId = 23u;
constexpr float kSurfaceDepth = 0.5f;
// A pixel inside the quad on every frame of the run: NDC x about -0.05.
constexpr uint32_t kProbeX = 30u;
constexpr uint32_t kProbeY = kTargetSize / 2u;
// The prepass and the motion variants compile on the first frame that draws them and publish at
// a later frame begin. The quad moves at most 0.04 NDC per frame, so it covers the probe for all
// of these frames.
constexpr int kMaxFrames = 10;
constexpr float kTolerance = 2e-3f;
constexpr const char* kProducerPassPrefix = "DeformationMotion[";

// Adds the x translation of the instance transform to the local position.
constexpr std::string_view kTranslationModifier = R"(vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return position + vec3(inst.modelMatrix[3].x, 0.0, 0.0);
}
)";

// Moves the vertex by the x of the normal it is handed: the normal of the pose of the endpoint being evaluated.
constexpr std::string_view kNormalPushModifier = R"(vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return position + vec3(GE_VertexNormal().x, 0.0, 0.0);
}
)";

constexpr uint64_t kRingSlotBytes = 65536;

// One run: the influence count, the x step of bone 1 and of the instance transform per frame,
// whether the mover reports last frame's palette offset, and how many other skinned deforming
// instances with a previous pose come before the drawn one in the scene (they are not drawn).
struct SkinnedModifierCase
{
    bool EightInfluences = false;
    float BoneStepX = 0.0f;
    float TransformStepX = 0.0f;
    bool PreviousPose = true;
    uint32_t OtherSkinnedInstances = 0;
    // Bone 1 shears x by z this much more each frame; the modifier then moves the vertex by its normal's x.
    float BoneShearStep = 0.0f;
};

struct MotionTexel
{
    float R = 0.0f;
    float G = 0.0f;
    float A = 0.0f;
};

// A quad at kSurfaceDepth. Each vertex weighs bone 0 and bone 1 by 0.5; with eight influences
// bone 1 is in the second set, so the first set alone sums to 0.5.
Mesh SkinnedQuad(bool eightInfluences)
{
    Mesh mesh{};
    mesh.Name = eightInfluences ? "SkinnedModifierQuad8" : "SkinnedModifierQuad4";
    mesh.Skinned = true;
    const Vector2 corners[] = {Vector2(-0.8f, -0.8f), Vector2(0.4f, -0.8f), Vector2(0.4f, 0.8f),
                               Vector2(-0.8f, 0.8f)};
    for (const Vector2& corner : corners)
    {
        Vertex vertex{};
        vertex.Position[0] = corner.x;
        vertex.Position[1] = corner.y;
        vertex.Position[2] = kSurfaceDepth;
        vertex.Normal[2] = -1.0f;
        mesh.Vertices.push_back(vertex);
        if (eightInfluences)
        {
            mesh.Joints0.insert(mesh.Joints0.end(), {0, 0, 0, 0});
            mesh.Weights0.insert(mesh.Weights0.end(), {0.5f, 0.0f, 0.0f, 0.0f});
            mesh.Joints1.insert(mesh.Joints1.end(), {1, 0, 0, 0});
            mesh.Weights1.insert(mesh.Weights1.end(), {0.5f, 0.0f, 0.0f, 0.0f});
        }
        else
        {
            mesh.Joints0.insert(mesh.Joints0.end(), {0, 1, 0, 0});
            mesh.Weights0.insert(mesh.Weights0.end(), {0.5f, 0.5f, 0.0f, 0.0f});
        }
    }
    mesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
    mesh.MinBounds[0] = -0.8f;
    mesh.MinBounds[1] = -0.8f;
    mesh.MinBounds[2] = kSurfaceDepth;
    mesh.MaxBounds[0] = 0.4f;
    mesh.MaxBounds[1] = 0.8f;
    mesh.MaxBounds[2] = kSurfaceDepth;
    return mesh;
}

TextureDesc DepthDesc()
{
    TextureDesc desc{};
    desc.width = kTargetSize;
    desc.height = kTargetSize;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    desc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    return desc;
}

bool ProducerDeclared(const RenderGraph::RGFrame& frame)
{
    const auto& graph = frame.Graph();
    for (size_t p = 0; p < graph.PassCount(); ++p)
    {
        const char* name = graph.PassName(static_cast<RenderGraph::RGPassId>(p));
        if (name && std::string_view(name).starts_with(kProducerPassPrefix))
            return true;
    }
    return false;
}

MotionTexel TexelAt(const ViewReadbackResult& image, uint32_t x, uint32_t y)
{
    const auto channel = [&image, x, y](uint32_t c)
    {
        uint16_t bits = 0;
        std::memcpy(&bits, image.pixels.data() + (static_cast<size_t>(y) * image.width + x) * 8u + c * 2u,
                    sizeof(bits));
        return Mathematics::HalfToFloat(bits);
    };
    return {channel(0u), channel(1u), channel(3u)};
}

// Points the material build of `rs` at `root` and registers there a material with the translation
// modifier, which is in the deformer lane.
void RegisterTranslationModifierMaterial(RenderServices& rs, const std::filesystem::path& root, Material*& material,
                                         std::string_view modifier = kTranslationModifier)
{
    const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
    std::ofstream(root / "translation_modifier.glsl", std::ios::binary | std::ios::trunc) << modifier;
    MaterialBuildContext context{};
    context.AdapterShaderDir = shaderDir;
    context.CacheRoot = root / "Shaders";
    context.IncludeDirs = {shaderDir};
    context.ProjectRoots = {root};
    rs.Materials().SetMaterialBuildContext(context);

    MaterialDocument document{};
    document.materialName = "SkinnedTranslationModifier";
    document.lightingModel = "StandardPBR";
    document.surfaceShader = "Surfaces/standard_pbr.glsl";
    document.vertexModifier = "translation_modifier.glsl";
    document.doubleSided = true;
    material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), document);
    ASSERT_NE(material, nullptr);
    ASSERT_TRUE(rs.Materials().SupportsDeformationMotionAt(material->GetGpuSceneMaterialIndex()))
        << "the material must be in the deformer lane";
}

// Draws the quad until a frame in which the producer declared its pass writes the probe pixel,
// and reads that pixel back.
void DrawSkinnedModifierMotion(IDevice* device, const SkinnedModifierCase& run, MotionTexel& texel)
{
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    ASSERT_NE(rs.GetGPUScene(), nullptr);
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_skinned_modifier_motion"));
    Material* material = nullptr;
    ASSERT_NO_FATAL_FAILURE(RegisterTranslationModifierMaterial(
        rs, root.Path(), material, run.BoneShearStep != 0.0f ? kNormalPushModifier : kTranslationModifier));

    const Mesh mesh = SkinnedQuad(run.EightInfluences);
    const MeshGPUHandle meshHandle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
    const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasJoints));
    ASSERT_EQ(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasJoints1), run.EightInfluences);

    const CameraId cameraId = rs.Views().AllocateCamera("SkinnedModifierMotion.Camera");
    CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj = Mathematics::Matrix4x4::Identity();
    camera.viewProj = Mathematics::Matrix4x4::Identity();
    rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("SkinnedModifierMotion.View", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    rs.Views().SetViewWorldId(viewId, kWorldId);
    ViewClearConfig clear{};
    clear.clearDepth = true;
    clear.clearDepthValue = 0.0f;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);
    const ViewDesc* view = rs.Views().FindViewDesc(viewId);
    ASSERT_NE(view, nullptr);

    GPUInstance instance{};
    instance.transform = Matrix4x4::Identity();
    instance.prevTransform = Matrix4x4::Identity();
    instance.normalMatrixCol0 = Vector3(1.0f, 0.0f, 0.0f);
    instance.normalMatrixCol1 = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    instance.normalMatrixCol2 = Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    instance.renderLayerMask = 1u;
    instance.meshIndex = entry->gpuMeshIndex;
    instance.materialIndex = material->GetGpuSceneMaterialIndex();
    instance.flags =
        DepthClassInstanceFlagBits(rs.Materials().GetMaterialDepthClass(material->GetGpuSceneMaterialIndex())) |
        (PackWorldKey16(kWorldId) << 16);
    instance.boundingCenter = Vector3(-0.2f, 0.0f, kSurfaceDepth);
    instance.boundingRadius = 2.0f;
    // Added first, so their indices are lower than the drawn instance's and the search steps right to reach it.
    std::vector<uint32_t> otherInstances;
    for (uint32_t other = 0; other < run.OtherSkinnedInstances; ++other)
        otherInstances.push_back(rs.GetGPUScene()->AddInstance(instance));
    const uint32_t instanceIndex = rs.GetGPUScene()->AddInstance(instance);
    const std::array<WorldSubmissionRecord, 1> submissions{
        WorldSubmissionRecord{viewId, meshHandle, material, instanceIndex, RenderLayerMask::Default(), 0u}};

    ViewMotionVectors motion;
    RenderGraph::Test::FramePools pools(device, RenderGraph::Test::FramePools::kDefaultRingSlots, kRingSlotBytes);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    uint32_t previousPaletteOffset = RenderServices::kNoPreviousSkinPalette;
    std::optional<MotionTexel> settled;
    for (int frameIndex = 0; frameIndex < kMaxFrames && !settled; ++frameIndex)
    {
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        rs.BeginWorldDrawFrame();
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex) + 1u);
        SkinPaletteAtlas& atlas = rs.GetSkinPaletteAtlas();
        atlas.BeginFrame(rs.GetPerFrameWritePool(), 2u);
        const float step = static_cast<float>(frameIndex);
        std::array<Matrix4x4, 2> bones = {Matrix4x4::Identity(),
                                          Matrix4x4::Translation(Vector3(run.BoneStepX * step, 0.0f, 0.0f))};
        bones[1][2][0] = run.BoneShearStep * step; // x += shear * z

        static_assert(sizeof(Matrix4x4) == 16u * sizeof(float));
        SkinPalette palette;
        palette.Write().assign(bones[0].Data(), bones[0].Data() + bones.size() * 16u);
        const PaletteAllocation pose = atlas.Upload(1u, palette, 2u);
        ASSERT_TRUE(pose.valid);
        instance.skinPaletteOffset = pose.OffsetInBones();
        ASSERT_NE(instance.skinPaletteOffset, 0u) << "slot 0 is the identity block: no live palette";
        instance.prevTransform = instance.transform;
        instance.transform = Matrix4x4::Translation(Vector3(run.TransformStepX * step, 0.0f, 0.0f));
        rs.GetGPUScene()->UpdateInstance(instanceIndex, instance);

        rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
        rs.BuildWorldBatchKeys();
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();
        for (const uint32_t other : otherInstances)
        {
            const RenderServices::FrameMoverRecord otherMotion[] = {
                {other, meshHandle, instance.skinPaletteOffset, instance.skinPaletteOffset}};
            rs.AddFrameMovers(otherMotion);
        }
        const RenderServices::FrameMoverRecord drawnMotion[] = {
            {instanceIndex, meshHandle, instance.skinPaletteOffset,
             run.PreviousPose ? previousPaletteOffset : RenderServices::kNoPreviousSkinPalette}};
        rs.AddFrameMovers(drawnMotion);
        previousPaletteOffset = instance.skinPaletteOffset;

        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture("SkinnedModifierMotion.Depth", DepthDesc());
        rs.ScheduleGpuSkinningAndRetarget(frame);
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        rs.ScheduleWorldBucketerDispatches(frame);
        ASSERT_TRUE(rs.AddWorldDepthPrepassForView(frame, viewId, depth, 0.0f).IsValid());

        ViewDeclare declare(frame, *view, rs, "SkinnedModifierMotion");
        declare.ViewDepth = depth;
        declare.RenderWidth = declare.OutputWidth = kTargetSize;
        declare.RenderHeight = declare.OutputHeight = kTargetSize;
        const RenderGraph::RGTexture motionVectors = motion.Declare(declare);
        ASSERT_TRUE(motionVectors.IsValid());
        const bool producerDeclared = ProducerDeclared(frame);
        frame.MarkOutput(motionVectors);
        const auto ticket = RequestTextureReadbackRG(device, frame, motionVectors, "SkinnedModifierMotion.Readback");
        ASSERT_TRUE(ticket);
        frame.Execute();
        OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
        device->WaitForIdle();

        ViewReadbackResult image{};
        ASSERT_TRUE(ticket->TryGet(image)) << "the motion-vector readback did not resolve";
        ASSERT_EQ(image.format, TextureFormat::R16G16B16A16_FLOAT);
        ASSERT_EQ(image.width, kTargetSize);
        const MotionTexel probe = TexelAt(image, kProbeX, kProbeY);
        if (producerDeclared && probe.A == 1.0f)
            settled = probe;
    }

    ASSERT_TRUE(settled.has_value()) << "the deforming-motion producer never wrote the quad in " << kMaxFrames
                                     << " frames, so its vector cannot be judged";
    texel = *settled;
    rs.Shutdown();
}

} // namespace

// Bone 1 moves 0.04 a frame, so the skinned vertex moves 0.02: 0.01 in UV. The transform moves
// 0.01 a frame and the modifier adds that translation again: 0.01 in UV for the two. Without a
// previous pose the skin's part is zero, as in the mover lane.
TEST(SkinnedDeformationMotion, ASkinnedMeshWithAVertexModifierWritesTheMotionOfBoth)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    struct Expected
    {
        const char* Name;
        SkinnedModifierCase Run;
        float R;
    };
    const Expected cases[] = {
        {"four influences, the pose alone", {false, 0.04f, 0.0f, true}, 0.01f},
        {"four influences, the pose, the modifier's input and the transform", {false, 0.04f, 0.01f, true}, 0.02f},
        {"eight influences, the pose, the modifier's input and the transform", {true, 0.04f, 0.01f, true}, 0.02f},
        {"no previous pose: the modifier's input and the transform", {false, 0.04f, 0.01f, false}, 0.01f},
        {"three entries in the list, the drawn instance last", {false, 0.04f, 0.01f, true, 2u}, 0.02f},
    };
    for (const Expected& expected : cases)
    {
        SCOPED_TRACE(expected.Name);
        MotionTexel texel{};
        DrawSkinnedModifierMotion(device.get(), expected.Run, texel);
        if (HasFatalFailure())
            break;
        EXPECT_NEAR(texel.R, expected.R, kTolerance);
        EXPECT_NEAR(texel.G, 0.0f, kTolerance);
    }
    device->Shutdown();
}

// Bone 1 shears x by z 0.08 more each frame; each vertex weighs it 0.5, so at shear s the skinned x moves by 0.25 s
// (z = 0.5) and the posed normal (0, 0, -1) gets x = -0.5 s. The modifier adds that x: the vertex moves -0.25 s, a
// motion of -0.02 NDC, -0.01 in UV, a frame. An endpoint that reads the other frame's posed normal writes +0.01: the
// current endpoint with last frame's normal (the adapter's reset before the current ModifyVertex left out), or the
// previous endpoint with this frame's (ge_PosePreviousModifierFrame left out).
TEST(SkinnedDeformationMotion, EachEndpointMovesAlongTheNormalOfItsOwnPose)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    for (const bool eightInfluences : {false, true})
    {
        SCOPED_TRACE(eightInfluences ? "eight influences" : "four influences");
        SkinnedModifierCase run{};
        run.EightInfluences = eightInfluences;
        run.BoneShearStep = 0.08f;
        MotionTexel texel{};
        DrawSkinnedModifierMotion(device.get(), run, texel);
        if (HasFatalFailure())
            break;
        EXPECT_NEAR(texel.R, -0.01f, kTolerance);
        EXPECT_NEAR(texel.G, 0.0f, kTolerance);
    }
    device->Shutdown();
}

// The producer uploads one entry per skinned instance whose material is in the deformer lane and that
// had a pose last frame, whatever its instance index: one such instance at a high index costs one entry.
TEST(SkinnedDeformationMotion, TheSkinHistoryUploadFollowsTheCountOfSkinnedDeformingInstances)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_skin_history_size"));
        Material* deforming = nullptr;
        ASSERT_NO_FATAL_FAILURE(RegisterTranslationModifierMaterial(rs, root.Path(), deforming));
        MaterialDocument stillDocument{};
        stillDocument.materialName = "StillSkin";
        stillDocument.lightingModel = "StandardPBR";
        const Material* still = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), stillDocument);
        ASSERT_NE(still, nullptr);
        ASSERT_FALSE(rs.Materials().SupportsDeformationMotionAt(still->GetGpuSceneMaterialIndex()));

        constexpr uint32_t kHighIndex = 4096u;
        constexpr uint32_t kStillIndex = 10u;
        constexpr uint32_t kLivePalette = 256u;
        std::vector<GPUInstance> instances(kHighIndex + 1u);
        for (GPUInstance& instance : instances)
            instance.materialIndex = deforming->GetGpuSceneMaterialIndex();
        instances[kStillIndex].materialIndex = still->GetGpuSceneMaterialIndex();
        const RenderServices::FrameMoverRecord movers[] = {
            {kHighIndex, {}, kLivePalette, 300u},
            {7u, {}, kLivePalette, 512u},
            {kStillIndex, {}, kLivePalette, 600u},                         // material does not deform
            {20u, {}, 0u, 700u},                                           // no live palette
            {30u, {}, kLivePalette, RenderServices::kNoPreviousSkinPalette}, // no pose last frame
        };

        Pipeline::PreviousSkinPoseList poses;
        Pipeline::CollectPreviousSkinPoses(movers, instances, rs.Materials(), poses);
        ASSERT_EQ(poses.Size(), 2u) << "one entry per skinned deforming instance with a previous pose, not one per "
                                       "instance index up to the highest";
        EXPECT_EQ(poses[0].InstanceIndex, 7u);
        EXPECT_EQ(poses[0].PaletteOffset, 512u);
        EXPECT_EQ(poses[1].InstanceIndex, kHighIndex);
        EXPECT_EQ(poses[1].PaletteOffset, 300u);
        rs.Shutdown();
    }
    device->Shutdown();
}
