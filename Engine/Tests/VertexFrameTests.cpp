// Quads drawn through the world pass, each beside the same quad with its transform baked into the vertices.
//
// A normal map on an instance with a mirror in its transform must light as on the same mirror baked into the mesh,
// as the import bakes it (winding reversed, tangent handedness negated). A mirror of two axes is a turn and changes
// nothing.
//
// A shader graph that moves each vertex along its Normal port must move a quad turned by its bone as it moves the
// same quad turned by its node: the port reads the posed normal.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/Systems/WorldInstanceRow.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/ShaderGraph/SgGraphCompiler.h"
#include "Rendering/ShaderGraph/SgGraphFileIO.h"
#include "Rendering/ShaderGraph/SgNodeReflector.h"

#include "FramePools.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using GameEngine::Mathematics::Vector2;

namespace
{

constexpr uint32_t kTargetSize = 64u;
constexpr uint64_t kWorldId = 31u;
constexpr uint32_t kProbe = kTargetSize / 2u;
constexpr int kMaxFrames = 40;
constexpr uint64_t kRingSlotBytes = 65536;
// One 8-bit step of rounding between two draws.
constexpr int kSameTolerance = 2;
// A mirror of the tangent moves the encoded normal by about 0.48 * 0.5 * 255 = 61 steps in one channel.
constexpr int kMirroredMinimum = 30;

using Texel = std::array<int, 4>;

// An unlit surface whose colour is the normal that a constant normal-map texel gives: a slope of 20 degrees between
// the tangent and the bitangent, so that a flip of either moves the colour.
constexpr std::string_view kTangentFrameSurface = R"(SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
#ifdef HAS_TANGENT
    vec3 n = normalize(sIn.TBN * vec3(0.242, 0.242, 0.940));
#else
    vec3 n = sIn.normalWS;
#endif
    o.baseColor = n * 0.5 + 0.5;
    return o;
}
)";

Matrix4x4 Scale(float x, float y, float z)
{
    const float columns[16] = {x, 0.0f, 0.0f, 0.0f, 0.0f, y, 0.0f, 0.0f, 0.0f, 0.0f, z, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    return Matrix4x4::FromColumnMajor(columns);
}

// Every vertex follows bone 1 alone.
void BindToBoneOne(Mesh& mesh)
{
    mesh.Skinned = true;
    for (size_t vertex = 0; vertex < mesh.Vertices.size(); ++vertex)
    {
        mesh.Joints0.insert(mesh.Joints0.end(), {1, 0, 0, 0});
        mesh.Weights0.insert(mesh.Weights0.end(), {1.0f, 0.0f, 0.0f, 0.0f});
    }
}

// A square at depth 0.5 facing the camera, tangent +X, with the scale (sx, sy, 1) baked into it as the import bakes a
// node's transform: the normal by the inverse transpose, the tangent by the matrix, and under a mirror (sx * sy < 0)
// the winding reversed and the handedness negated (ModelAssetLoadGltf.cpp, the node bake).
Mesh NormalMappedQuad(float sx, float sy, bool skinned)
{
    constexpr float kHalf = 0.6f;
    const bool mirror = sx * sy < 0.0f;
    Mesh mesh{};
    mesh.Name = "NormalMappedQuad";
    const Vector2 corners[] = {Vector2(-kHalf, -kHalf), Vector2(kHalf, -kHalf), Vector2(kHalf, kHalf),
                               Vector2(-kHalf, kHalf)};
    for (const Vector2& corner : corners)
    {
        Vertex vertex{};
        vertex.Position[0] = corner.x * sx;
        vertex.Position[1] = corner.y * sy;
        vertex.Position[2] = 0.5f;
        vertex.Normal[2] = -1.0f;
        vertex.TexCoords[0] = corner.x > 0.0f ? 1.0f : 0.0f;
        vertex.TexCoords[1] = corner.y > 0.0f ? 0.0f : 1.0f;
        vertex.Tangent[0] = sx;
        vertex.Tangent[3] = mirror ? -1.0f : 1.0f;
        mesh.Vertices.push_back(vertex);
    }
    mesh.Indices = mirror ? std::vector<uint32_t>{0u, 2u, 1u, 0u, 3u, 2u} : std::vector<uint32_t>{0u, 1u, 2u, 0u, 2u, 3u};
    mesh.MinBounds[0] = -kHalf;
    mesh.MinBounds[1] = -kHalf;
    mesh.MinBounds[2] = 0.5f;
    mesh.MaxBounds[0] = kHalf;
    mesh.MaxBounds[1] = kHalf;
    mesh.MaxBounds[2] = 0.5f;
    mesh.Name += skinned ? ".Skinned" : ".Static";
    if (skinned)
        BindToBoneOne(mesh);
    return mesh;
}

// One draw: `mesh` with node transform `node` and bone 1 at `bone`, seen through `viewProj` (view identity).
struct DrawSpec
{
    const Mesh* MeshToDraw = nullptr;
    Matrix4x4 Node = Matrix4x4::Identity();
    Matrix4x4 Bone = Matrix4x4::Identity();
    Matrix4x4 ViewProj = Matrix4x4::Identity();
    float BoundsDepth = 0.5f;
};

// The surface and vertex modifier files of the material, written into the test's folder.
struct MaterialSpec
{
    std::string SurfaceFile;
    std::string SurfaceText;
    bool SurfaceIsVertexModifier = false;
};

void RegisterMaterial(RenderServices& rs, const std::filesystem::path& root, const MaterialSpec& spec,
                      Material*& material)
{
    const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
    MaterialBuildContext context{};
    context.AdapterShaderDir = shaderDir;
    context.CacheRoot = root / "Shaders";
    context.IncludeDirs = {shaderDir};
    context.ProjectRoots = {root};
    rs.Materials().SetMaterialBuildContext(context);
    std::ofstream(root / spec.SurfaceFile, std::ios::binary | std::ios::trunc) << spec.SurfaceText;

    MaterialDocument document{};
    document.materialName = "VertexFrame";
    document.lightingModel = "Unlit";
    document.surfaceShader = spec.SurfaceFile;
    if (spec.SurfaceIsVertexModifier)
        document.vertexModifier = spec.SurfaceFile;
    document.doubleSided = true;
    material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), document);
    ASSERT_NE(material, nullptr);
}

TextureDesc ColourDesc(TextureFormat format, uint32_t usage)
{
    TextureDesc desc{};
    desc.width = kTargetSize;
    desc.height = kTargetSize;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = usage;
    return desc;
}

Texel TexelAt(const ViewReadbackResult& image, uint32_t x, uint32_t y)
{
    const size_t offset = (static_cast<size_t>(y) * image.width + x) * 4u;
    return {image.pixels[offset + 0u], image.pixels[offset + 1u], image.pixels[offset + 2u], image.pixels[offset + 3u]};
}

int LargestChannelDifference(const Texel& a, const Texel& b)
{
    int largest = 0;
    for (size_t c = 0; c < 3u; ++c)
        largest = std::max(largest, std::abs(a[c] - b[c]));
    return largest;
}

// Draws `draw` until the probe pixel is drawn and equal in two frames in a row, and reads the image.
void DrawSettled(IDevice* device, const MaterialSpec& materialSpec, const DrawSpec& draw, ViewReadbackResult& out)
{
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    ASSERT_NE(rs.GetGPUScene(), nullptr);
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_vertex_frame"));
    Material* material = nullptr;
    ASSERT_NO_FATAL_FAILURE(RegisterMaterial(rs, root.Path(), materialSpec, material));

    const Mesh& mesh = *draw.MeshToDraw;
    const MeshGPUHandle meshHandle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
    const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasTangent));

    const CameraId cameraId = rs.Views().AllocateCamera("VertexFrame.Camera");
    CameraData camera{};
    camera.view = Matrix4x4::Identity();
    camera.proj = draw.ViewProj;
    camera.viewProj = draw.ViewProj;
    rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("VertexFrame.View", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    rs.Views().SetViewWorldId(viewId, kWorldId);
    // Alpha 0 marks a pixel that no colour draw wrote.
    ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearColorValue.a = 0.0f;
    clear.clearDepth = true;
    clear.clearDepthValue = 0.0f;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

    // The row the game builds: the normal matrix and the mirror bit come from the transform.
    const uint32_t flags =
        DepthClassInstanceFlagBits(rs.Materials().GetMaterialDepthClass(material->GetGpuSceneMaterialIndex())) |
        (PackWorldKey16(kWorldId) << 16);
    GPUInstance instance{};
    BuildGpuInstancePayload(instance, draw.Node, draw.Node, true, Mathematics::Vector3(0.0f, 0.0f, draw.BoundsDepth),
                            4.0f, entry->gpuMeshIndex, material->GetGpuSceneMaterialIndex(), flags, 0.0f, 0.0f, 0u, 0u,
                            0, 0, 0, RenderLayerMask::Default());
    const uint32_t instanceIndex = rs.GetGPUScene()->AddInstance(instance);
    const std::array<WorldSubmissionRecord, 1> submissions{
        WorldSubmissionRecord{viewId, meshHandle, material, instanceIndex, RenderLayerMask::Default(), 0u}};

    RenderGraph::Test::FramePools pools(device, RenderGraph::Test::FramePools::kDefaultRingSlots, kRingSlotBytes);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const uint32_t readable = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferSrc);
    std::optional<Texel> previous;
    bool settled = false;
    for (int frameIndex = 0; frameIndex < kMaxFrames && !settled; ++frameIndex)
    {
        ASSERT_TRUE(device->BeginFrame());
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        rs.BeginWorldDrawFrame();
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex) + 1u);
        if (mesh.Skinned)
        {
            SkinPaletteAtlas& atlas = rs.GetSkinPaletteAtlas();
            atlas.BeginFrame(rs.GetPerFrameWritePool(), 2u);
            const std::array<Matrix4x4, 2> bones = {Matrix4x4::Identity(), draw.Bone};
            static_assert(sizeof(Matrix4x4) == 16u * sizeof(float));
            SkinPalette palette;
            palette.Write().assign(bones[0].Data(), bones[0].Data() + bones.size() * 16u);
            const PaletteAllocation pose = atlas.Upload(1u, palette, 2u);
            ASSERT_TRUE(pose.valid);
            instance.skinPaletteOffset = pose.OffsetInBones();
            ASSERT_NE(instance.skinPaletteOffset, 0u) << "slot 0 is the identity block: no live palette";
            rs.GetGPUScene()->UpdateInstance(instanceIndex, instance);
        }

        rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
        rs.BuildWorldBatchKeys();
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();
        ExtractedLight sun{};
        sun.type = Components::LightType::Directional;
        sun.castsLight = 1u;
        sun.intensity = 1.0f;
        sun.directionWS[2] = 1.0f;
        rs.SubmitLight(kWorldId, sun);
        rs.WriteViewLightBuffer(viewId);

        RenderServices::WorldPassTargetsRG targets{};
        targets.Depth = frame.ImportPersistentTexture(
            "VertexFrame.Depth",
            ColourDesc(TextureFormat::D32_FLOAT, static_cast<uint32_t>(TextureUsage::DepthStencil) | readable));
        targets.Color = frame.ImportPersistentTexture(
            "VertexFrame.Colour",
            ColourDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget) | readable));
        rs.ScheduleGpuSkinningAndRetarget(frame);
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        rs.ScheduleWorldBucketerDispatches(frame);
        const auto world = rs.AddWorldPassForView(frame, viewId, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        frame.MarkOutput(world.EffectiveColor);
        const auto ticket = RequestTextureReadbackRG(device, frame, world.EffectiveColor, "VertexFrame.Readback");
        ASSERT_TRUE(ticket);
        frame.Execute();
        OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
        device->WaitForIdle();

        ViewReadbackResult image{};
        ASSERT_TRUE(ticket->TryGet(image)) << "the colour readback did not resolve";
        ASSERT_EQ(image.width, kTargetSize);
        ASSERT_EQ(image.pixels.size(), static_cast<size_t>(kTargetSize) * kTargetSize * 4u);
        const Texel probe = TexelAt(image, kProbe, kProbe);
        device->Present();
        if (probe[3] != 0 && previous == probe)
        {
            settled = true;
            out = std::move(image);
        }
        previous = probe;
    }
    ASSERT_TRUE(settled) << "the quad did not draw the probe pixel twice alike in " << kMaxFrames << " frames";
    rs.Shutdown();
}

Texel ProbeOf(IDevice* device, const MaterialSpec& material, const DrawSpec& draw)
{
    ViewReadbackResult image{};
    DrawSettled(device, material, draw, image);
    return image.pixels.empty() ? Texel{} : TexelAt(image, kProbe, kProbe);
}

// The first and the last column the draw covered in the probe row.
std::array<int, 2> CoveredColumns(const ViewReadbackResult& image)
{
    std::array<int, 2> columns = {-1, -1};
    for (uint32_t x = 0; x < kTargetSize; ++x)
    {
        if (TexelAt(image, x, kProbe)[3] == 0)
            continue;
        if (columns[0] < 0)
            columns[0] = static_cast<int>(x);
        columns[1] = static_cast<int>(x);
    }
    return columns;
}

} // namespace

// A normal map on an instance mirrored by its transform lights as on the same mirror baked into its vertices, static
// and skinned. A mirror of two axes is a turn: it lights as the baked turn before and after. The control: the baked
// mirror moves the colour, so the tangent frame reaches it.
TEST(MirroredTangentFrame, ANormalMapOnAMirroredInstanceLightsAsOnTheMirrorBakedIntoItsVertices)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    const MaterialSpec material{"tangent_frame_surface.glsl", std::string(kTangentFrameSurface), false};
    struct Row
    {
        const char* Name;
        float Sx;
        float Sy;
        bool Skinned;
    };
    const Row rows[] = {{"static, scale (-1, 1, 1)", -1.0f, 1.0f, false},
                        {"skinned, scale (-1, 1, 1)", -1.0f, 1.0f, true},
                        {"static, scale (-1, -1, 1)", -1.0f, -1.0f, false}};
    for (const Row& row : rows)
    {
        SCOPED_TRACE(row.Name);
        const Mesh plain = NormalMappedQuad(1.0f, 1.0f, row.Skinned);
        const Mesh baked = NormalMappedQuad(row.Sx, row.Sy, row.Skinned);
        DrawSpec byInstance{};
        byInstance.MeshToDraw = &plain;
        byInstance.Node = Scale(row.Sx, row.Sy, 1.0f);
        DrawSpec byVertices{};
        byVertices.MeshToDraw = &baked;
        DrawSpec unmirrored{};
        unmirrored.MeshToDraw = &plain;

        const Texel instanceTexel = ProbeOf(device.get(), material, byInstance);
        if (HasFatalFailure())
            break;
        const Texel bakedTexel = ProbeOf(device.get(), material, byVertices);
        if (HasFatalFailure())
            break;
        const Texel plainTexel = ProbeOf(device.get(), material, unmirrored);
        if (HasFatalFailure())
            break;
        EXPECT_GE(LargestChannelDifference(bakedTexel, plainTexel), kMirroredMinimum)
            << "the baked mirror did not move the encoded normal: the draw has no tangent frame";
        EXPECT_LE(LargestChannelDifference(instanceTexel, bakedTexel), kSameTolerance)
            << "instance (" << instanceTexel[0] << ", " << instanceTexel[1] << ", " << instanceTexel[2] << ") baked ("
            << bakedTexel[0] << ", " << bakedTexel[1] << ", " << bakedTexel[2] << ")";
    }
    device->Shutdown();
}

namespace
{

// x goes to -z, z goes to x: a turn of 90 degrees about +Y, column-major.
constexpr float kTurnAboutYColumnMajor[16] = {0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                              1.0f, 0.0f, 0.0f,  0.0f, 0.0f, 0.0f, 0.0f, 1.0f};

// A square in the plane x = -2 facing +X, bound to bone 1. Turned about +Y it lies at z = 2 and faces the camera
// (normal -Z), centred on the probe.
Mesh EdgeOnQuad()
{
    constexpr float kHalf = 0.6f;
    Mesh mesh{};
    mesh.Name = "EdgeOnQuad";
    const Vector2 corners[] = {Vector2(-kHalf, -kHalf), Vector2(kHalf, -kHalf), Vector2(kHalf, kHalf),
                               Vector2(-kHalf, kHalf)};
    for (const Vector2& corner : corners)
    {
        Vertex vertex{};
        vertex.Position[0] = -2.0f;
        vertex.Position[1] = corner.y;
        vertex.Position[2] = corner.x;
        vertex.Normal[0] = 1.0f;
        vertex.TexCoords[0] = corner.x > 0.0f ? 1.0f : 0.0f;
        vertex.TexCoords[1] = corner.y > 0.0f ? 0.0f : 1.0f;
        vertex.Tangent[2] = 1.0f;
        vertex.Tangent[3] = 1.0f;
        mesh.Vertices.push_back(vertex);
    }
    mesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
    mesh.MinBounds[0] = -2.0f;
    mesh.MinBounds[1] = -kHalf;
    mesh.MinBounds[2] = -kHalf;
    mesh.MaxBounds[0] = -2.0f;
    mesh.MaxBounds[1] = kHalf;
    mesh.MaxBounds[2] = kHalf;
    BindToBoneOne(mesh);
    return mesh;
}

// A graph whose vertex output moves each vertex by its Normal port, compiled as the editor compiles it.
std::string PushAlongNormalGraph()
{
    using namespace GameEngine::ShaderGraph;
    SgGraphDocument doc;
    doc.GraphName = "PushAlongNormal";
    doc.Nodes.push_back({"in", "EngineInput", 0.f, 0.f, {}});
    doc.Nodes.push_back({"out", "SurfaceOutput", 200.f, 0.f, {}});
    doc.Nodes.push_back({"vout", "VertexOutput", 200.f, 200.f, {}});
    doc.Edges.push_back({"in", "Normal", "vout", "PositionOffset"});
    const auto library = SgNodeReflector::BuildIndex(GetEngineGraphNodesRoot(), {});
    const SgCompileResult result = SgGraphCompiler::Compile(doc, library);
    EXPECT_TRUE(result.Success) << (result.Errors.empty() ? "" : result.Errors.front().Message);
    return result.Body;
}

} // namespace

// A graph that moves each vertex one unit along its Normal port moves a quad turned 90 degrees by its bone as it
// moves the same quad turned by its node: toward the camera, so the quad covers the same columns. With the rest-pose
// normal the bone's quad slides one unit sideways. The depth range is 4 units, so both stay in view.
TEST(GraphVertexNormal, AGraphThatMovesAlongTheNormalMovesABoneTurnedQuadAsANodeTurnedOne)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    const std::string body = PushAlongNormalGraph();
    ASSERT_FALSE(body.empty());
    const MaterialSpec material{"push_along_normal.glsl", body, true};
    const Mesh mesh = EdgeOnQuad();
    const Matrix4x4 turn = Matrix4x4::FromColumnMajor(kTurnAboutYColumnMajor);

    DrawSpec byBone{};
    byBone.MeshToDraw = &mesh;
    byBone.Bone = turn;
    byBone.ViewProj = Scale(1.0f, 1.0f, 0.25f);
    byBone.BoundsDepth = 1.5f;
    DrawSpec byNode = byBone;
    byNode.Bone = Matrix4x4::Identity();
    byNode.Node = turn;

    ViewReadbackResult boneImage{};
    ASSERT_NO_FATAL_FAILURE(DrawSettled(device.get(), material, byBone, boneImage));
    ViewReadbackResult nodeImage{};
    ASSERT_NO_FATAL_FAILURE(DrawSettled(device.get(), material, byNode, nodeImage));
    const std::array<int, 2> boneColumns = CoveredColumns(boneImage);
    const std::array<int, 2> nodeColumns = CoveredColumns(nodeImage);
    EXPECT_LT(nodeColumns[0], static_cast<int>(kProbe) - 10) << "the node's quad is not centred on the probe";
    EXPECT_GT(nodeColumns[1], static_cast<int>(kProbe) + 10) << "the node's quad is not centred on the probe";
    EXPECT_LE(std::abs(boneColumns[0] - nodeColumns[0]), 1)
        << "bone columns " << boneColumns[0] << ".." << boneColumns[1] << ", node columns " << nodeColumns[0] << ".."
        << nodeColumns[1];
    EXPECT_LE(std::abs(boneColumns[1] - nodeColumns[1]), 1)
        << "bone columns " << boneColumns[0] << ".." << boneColumns[1] << ", node columns " << nodeColumns[0] << ".."
        << nodeColumns[1];
    device->Shutdown();
}
