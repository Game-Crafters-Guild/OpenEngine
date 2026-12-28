// A skinned quad with a tangent, drawn through the world pass with a surface that writes its tangent-frame normal
// as colour. The same turn of 90 degrees about the quad's normal comes once from the bone and once from the node:
// the normal-mapped detail must come out the same, so the tangent must turn with the bone.
//
// A skinned Mask card with a tangent draws its prepass depth on a program without the tangent (the depth layout
// strips it) and its colour at depth Equal on the program with it. The second test bends such a card over two
// bones, sees it at an angle, and asks that the colour pass draws every pixel the prepass wrote.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/PrepassTestedHeadSet.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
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
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"

#include "FramePools.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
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

namespace GameEngine::Engine::Renderer
{
struct PrepassTestedHeadSetTestAccess
{
    static std::span<const uint64_t> Heads(const PrepassTestedHeadSet& set) { return set.m_Heads; }
};
} // namespace GameEngine::Engine::Renderer

namespace
{

constexpr uint32_t kTargetSize = 64u;
constexpr uint64_t kWorldId = 29u;
constexpr float kSurfaceDepth = 0.5f;
constexpr float kHalfSize = 0.6f;
constexpr uint32_t kProbe = kTargetSize / 2u;
// The colour pipeline compiles on the first frame that draws it and publishes at a later frame begin.
constexpr int kMaxFrames = 40;
// One 8-bit step of rounding between two draws of the same frame.
constexpr int kSameTolerance = 2;
// A turned tangent moves the encoded normal by about 0.34 * 0.5 * 255 = 44 steps in two channels.
constexpr int kTurnedMinimum = 20;
constexpr uint64_t kRingSlotBytes = 65536;

// An unlit surface whose colour is the normal that a constant normal-map texel gives: a slope of 20 degrees toward
// the tangent. Without a tangent frame it writes the vertex normal, which the turn about the normal leaves alone.
constexpr std::string_view kTangentFrameSurface = R"(SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
#ifdef HAS_TANGENT
    vec3 n = normalize(sIn.TBN * vec3(0.342, 0.0, 0.940));
#else
    vec3 n = sIn.normalWS;
#endif
    o.baseColor = n * 0.5 + 0.5;
    return o;
}
)";

// Where the turn of 90 degrees about +Z comes from.
enum class Turn
{
    None,
    Bone,
    Node,
};

using Texel = std::array<int, 4>;

// x goes to y: a turn of 90 degrees about +Z, column-major.
constexpr float kTurnColumnMajor[16] = {0.0f, 1.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f,
                                        0.0f, 0.0f, 1.0f, 0.0f, 0.0f,  0.0f, 0.0f, 1.0f};

// A square at kSurfaceDepth, centered on the probe, with tangent +X. Every vertex follows bone 1 alone; with eight
// influences half of bone 1 is in each set.
Mesh SkinnedTangentQuad(bool eightInfluences)
{
    Mesh mesh{};
    mesh.Name = eightInfluences ? "SkinnedTangentQuad8" : "SkinnedTangentQuad4";
    mesh.Skinned = true;
    const Vector2 corners[] = {Vector2(-kHalfSize, -kHalfSize), Vector2(kHalfSize, -kHalfSize),
                               Vector2(kHalfSize, kHalfSize), Vector2(-kHalfSize, kHalfSize)};
    for (const Vector2& corner : corners)
    {
        Vertex vertex{};
        vertex.Position[0] = corner.x;
        vertex.Position[1] = corner.y;
        vertex.Position[2] = kSurfaceDepth;
        vertex.Normal[2] = -1.0f;
        vertex.TexCoords[0] = corner.x > 0.0f ? 1.0f : 0.0f;
        vertex.TexCoords[1] = corner.y > 0.0f ? 0.0f : 1.0f;
        vertex.Tangent[0] = 1.0f;
        vertex.Tangent[3] = 1.0f;
        mesh.Vertices.push_back(vertex);
        if (eightInfluences)
        {
            mesh.Joints0.insert(mesh.Joints0.end(), {1, 0, 0, 0});
            mesh.Weights0.insert(mesh.Weights0.end(), {0.5f, 0.0f, 0.0f, 0.0f});
            mesh.Joints1.insert(mesh.Joints1.end(), {1, 0, 0, 0});
            mesh.Weights1.insert(mesh.Weights1.end(), {0.5f, 0.0f, 0.0f, 0.0f});
        }
        else
        {
            mesh.Joints0.insert(mesh.Joints0.end(), {1, 0, 0, 0});
            mesh.Weights0.insert(mesh.Weights0.end(), {1.0f, 0.0f, 0.0f, 0.0f});
        }
    }
    mesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
    mesh.MinBounds[0] = -kHalfSize;
    mesh.MinBounds[1] = -kHalfSize;
    mesh.MinBounds[2] = kSurfaceDepth;
    mesh.MaxBounds[0] = kHalfSize;
    mesh.MaxBounds[1] = kHalfSize;
    mesh.MaxBounds[2] = kSurfaceDepth;
    return mesh;
}

TextureDesc TargetDesc(TextureFormat format, uint32_t usage)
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

// Points the material build of `rs` at the staged shaders and at `root` for the test's own files.
void PointMaterialBuildAt(RenderServices& rs, const std::filesystem::path& root)
{
    const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
    MaterialBuildContext context{};
    context.AdapterShaderDir = shaderDir;
    context.CacheRoot = root / "Shaders";
    context.IncludeDirs = {shaderDir};
    context.ProjectRoots = {root};
    rs.Materials().SetMaterialBuildContext(context);
}

// Points the material build of `rs` at `root` and registers there the unlit tangent-frame material.
void RegisterTangentFrameMaterial(RenderServices& rs, const std::filesystem::path& root, Material*& material)
{
    ASSERT_NO_FATAL_FAILURE(PointMaterialBuildAt(rs, root));
    std::ofstream(root / "tangent_frame_surface.glsl", std::ios::binary | std::ios::trunc) << kTangentFrameSurface;

    MaterialDocument document{};
    document.materialName = "SkinnedTangentFrame";
    document.lightingModel = "Unlit";
    document.surfaceShader = "tangent_frame_surface.glsl";
    document.doubleSided = true;
    material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), document);
    ASSERT_NE(material, nullptr);
}

// A sun from the camera into the scene, so that no light direction in the forward shader is zero.
void SubmitASun(RenderServices& rs, ViewId viewId)
{
    ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.castsLight = 1u;
    sun.intensity = 1.0f;
    sun.directionWS[2] = 1.0f;
    rs.SubmitLight(kWorldId, sun);
    rs.WriteViewLightBuffer(viewId);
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

// Draws the quad turned by `turn` until the probe pixel is drawn and equal in two frames in a row, and reads it.
void DrawTangentFrame(IDevice* device, bool eightInfluences, Turn turn, Texel& texel)
{
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    ASSERT_NE(rs.GetGPUScene(), nullptr);
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_skinned_tangent_frame"));
    Material* material = nullptr;
    ASSERT_NO_FATAL_FAILURE(RegisterTangentFrameMaterial(rs, root.Path(), material));

    const Mesh mesh = SkinnedTangentQuad(eightInfluences);
    const MeshGPUHandle meshHandle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
    const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasTangent));
    ASSERT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasJoints));
    ASSERT_EQ(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasJoints1), eightInfluences);

    const CameraId cameraId = rs.Views().AllocateCamera("SkinnedTangentFrame.Camera");
    CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj = Mathematics::Matrix4x4::Identity();
    camera.viewProj = Mathematics::Matrix4x4::Identity();
    rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("SkinnedTangentFrame.View", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    rs.Views().SetViewWorldId(viewId, kWorldId);
    // Alpha 0 marks a pixel that no colour draw wrote.
    ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearColorValue.a = 0.0f;
    clear.clearDepth = true;
    clear.clearDepthValue = 0.0f;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

    const Matrix4x4 turned = Matrix4x4::FromColumnMajor(kTurnColumnMajor);
    GPUInstance instance{};
    instance.transform = turn == Turn::Node ? turned : Matrix4x4::Identity();
    instance.prevTransform = instance.transform;
    if (turn == Turn::Node)
    {
        instance.normalMatrixCol0 = Vector3(0.0f, 1.0f, 0.0f);
        instance.normalMatrixCol1 = Vector4(-1.0f, 0.0f, 0.0f, 0.0f);
    }
    else
    {
        instance.normalMatrixCol0 = Vector3(1.0f, 0.0f, 0.0f);
        instance.normalMatrixCol1 = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    }
    instance.normalMatrixCol2 = Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    instance.renderLayerMask = 1u;
    instance.meshIndex = entry->gpuMeshIndex;
    instance.materialIndex = material->GetGpuSceneMaterialIndex();
    instance.flags =
        DepthClassInstanceFlagBits(rs.Materials().GetMaterialDepthClass(material->GetGpuSceneMaterialIndex())) |
        (PackWorldKey16(kWorldId) << 16);
    instance.boundingCenter = Vector3(0.0f, 0.0f, kSurfaceDepth);
    instance.boundingRadius = 2.0f;
    const uint32_t instanceIndex = rs.GetGPUScene()->AddInstance(instance);
    const std::array<WorldSubmissionRecord, 1> submissions{
        WorldSubmissionRecord{viewId, meshHandle, material, instanceIndex, RenderLayerMask::Default(), 0u}};

    RenderGraph::Test::FramePools pools(device, RenderGraph::Test::FramePools::kDefaultRingSlots, kRingSlotBytes);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const uint32_t readable = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferSrc);
    std::optional<Texel> previous;
    std::optional<Texel> settled;
    for (int frameIndex = 0; frameIndex < kMaxFrames && !settled; ++frameIndex)
    {
        ASSERT_TRUE(device->BeginFrame());
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        rs.BeginWorldDrawFrame();
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex) + 1u);
        SkinPaletteAtlas& atlas = rs.GetSkinPaletteAtlas();
        atlas.BeginFrame(rs.GetPerFrameWritePool(), 2u);
        const std::array<Matrix4x4, 2> bones = {Matrix4x4::Identity(),
                                                turn == Turn::Bone ? turned : Matrix4x4::Identity()};
        static_assert(sizeof(Matrix4x4) == 16u * sizeof(float));
        SkinPalette palette;
        palette.Write().assign(bones[0].Data(), bones[0].Data() + bones.size() * 16u);
        const PaletteAllocation pose = atlas.Upload(1u, palette, 2u);
        ASSERT_TRUE(pose.valid);
        instance.skinPaletteOffset = pose.OffsetInBones();
        ASSERT_NE(instance.skinPaletteOffset, 0u) << "slot 0 is the identity block: no live palette";
        rs.GetGPUScene()->UpdateInstance(instanceIndex, instance);

        rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
        rs.BuildWorldBatchKeys();
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();
        SubmitASun(rs, viewId);

        RenderServices::WorldPassTargetsRG targets{};
        targets.Depth = frame.ImportPersistentTexture(
            "SkinnedTangentFrame.Depth",
            TargetDesc(TextureFormat::D32_FLOAT, static_cast<uint32_t>(TextureUsage::DepthStencil) | readable));
        targets.Color = frame.ImportPersistentTexture(
            "SkinnedTangentFrame.Colour",
            TargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget) | readable));
        rs.ScheduleGpuSkinningAndRetarget(frame);
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        rs.ScheduleWorldBucketerDispatches(frame);
        const auto world = rs.AddWorldPassForView(frame, viewId, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        frame.MarkOutput(world.EffectiveColor);
        const auto ticket =
            RequestTextureReadbackRG(device, frame, world.EffectiveColor, "SkinnedTangentFrame.Readback");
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
            settled = probe;
        previous = probe;
    }

    ASSERT_TRUE(settled.has_value()) << "the quad did not draw the probe pixel twice alike in " << kMaxFrames
                                     << " frames";
    texel = *settled;
    rs.Shutdown();
}

// The bent card: 8 by 8 cells at depth 1, seen from 1.9 units at an angle. It covers about 1000 pixels of the target.
constexpr uint32_t kCardCells = 8u;
constexpr float kCardDepth = 1.0f;
constexpr uint32_t kMinCardPixels = 300u;
// The game's world pass: instanced draws, so the Mask head's colour variant is the one a game asks for.
constexpr MaterialKeyword kCardPassKeywords = MaterialKeyword::Instanced;

// A Mask surface that keeps four fifths of the card: a stripe of every fifth of U is cut. The colour is the
// normal-mapped normal, as in the first test; the coverage does not read the tangent frame.
constexpr std::string_view kMaskedCardSurface = R"(SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();
#ifdef HAS_TANGENT
    o.baseColor = normalize(sIn.TBN * vec3(0.342, 0.0, 0.940)) * 0.5 + 0.5;
#endif
    o.opacity = fract(sIn.uv0.x * 5.0) < 0.2 ? 0.0 : 1.0;
    return o;
}
)";

// The control's vertex modifier: only the colour program, the one without GE_DEPTH_ONLY_FRAGMENT, moves each skinned
// vertex, by eight units in the last place in z. The prepass reads the same vertex layout (DepthHeadVertexFlags). The
// colour pass tests Equal against D32_FLOAT, where eight units are about eight depth steps, so every pixel drops.
constexpr std::string_view kNudgedModifier = R"glsl(// Moves the colour program's vertex by a very small step.
vec3 ModifyVertex(vec3 position, inout InstanceData inst)
{
#ifndef GE_DEPTH_ONLY_FRAGMENT
    return vec3(position.xy, uintBitsToFloat(floatBitsToUint(position.z) + 8u));
#else
    return position;
#endif
}
)glsl";

// What the colour pass drew of the pixels the prepass wrote, in one settled frame on the Equal pipeline.
struct PrepassCoverage
{
    uint32_t PrepassPixels = 0; // pixels the prepass wrote a depth to
    uint32_t Dropped = 0;       // of those, pixels the colour pass did not draw
};

// A card of kCardCells by kCardCells cells at kCardDepth with tangent +X. Bone 0 holds its left side and bone 1 its
// right side, blended across the card with weights that are not powers of two. With eight influences the weight of
// each bone is split unevenly over the two sets.
Mesh BentCard(bool eightInfluences)
{
    Mesh mesh{};
    mesh.Name = eightInfluences ? "BentMaskedCard8" : "BentMaskedCard4";
    mesh.Skinned = true;
    for (uint32_t row = 0; row <= kCardCells; ++row)
    {
        for (uint32_t column = 0; column <= kCardCells; ++column)
        {
            const float u = static_cast<float>(column) / static_cast<float>(kCardCells);
            const float v = static_cast<float>(row) / static_cast<float>(kCardCells);
            Vertex vertex{};
            vertex.Position[0] = (u - 0.5f) * 2.0f * kHalfSize;
            vertex.Position[1] = (0.5f - v) * 2.0f * kHalfSize;
            vertex.Position[2] = kCardDepth;
            vertex.Normal[2] = -1.0f;
            vertex.TexCoords[0] = u;
            vertex.TexCoords[1] = v;
            vertex.Tangent[0] = 1.0f;
            vertex.Tangent[3] = 1.0f;
            mesh.Vertices.push_back(vertex);
            const float right = 0.05f + 0.9f * u;
            mesh.Joints0.insert(mesh.Joints0.end(), {0, 1, 0, 0});
            if (eightInfluences)
            {
                mesh.Weights0.insert(mesh.Weights0.end(), {0.6f * (1.0f - right), 0.3f * right, 0.0f, 0.0f});
                mesh.Joints1.insert(mesh.Joints1.end(), {0, 1, 0, 0});
                mesh.Weights1.insert(mesh.Weights1.end(), {0.4f * (1.0f - right), 0.7f * right, 0.0f, 0.0f});
            }
            else
            {
                mesh.Weights0.insert(mesh.Weights0.end(), {1.0f - right, right, 0.0f, 0.0f});
            }
        }
    }
    const uint32_t rowVertices = kCardCells + 1u;
    for (uint32_t row = 0; row < kCardCells; ++row)
    {
        for (uint32_t column = 0; column < kCardCells; ++column)
        {
            const uint32_t topLeft = row * rowVertices + column;
            const uint32_t bottomLeft = topLeft + rowVertices;
            mesh.Indices.insert(mesh.Indices.end(),
                                {topLeft, topLeft + 1u, bottomLeft + 1u, topLeft, bottomLeft + 1u, bottomLeft});
        }
    }
    mesh.MinBounds[0] = -kHalfSize;
    mesh.MinBounds[1] = -kHalfSize;
    mesh.MinBounds[2] = kCardDepth;
    mesh.MaxBounds[0] = kHalfSize;
    mesh.MaxBounds[1] = kHalfSize;
    mesh.MaxBounds[2] = kCardDepth;
    return mesh;
}

// The bent pose: bone 0 turns 0.31 rad about Y and bone 1 turns 0.53 rad about X, both about the card's center,
// with small offsets, so the blended rows have bits that a sum in another order rounds differently. Column-major.
std::array<Matrix4x4, 2> BentPose()
{
    const float cy = std::cos(0.31f);
    const float sy = std::sin(0.31f);
    const float cx = std::cos(0.53f);
    const float sx = std::sin(0.53f);
    const float aboutY[16] = {cy,  0.0f, -sy, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, sy, 0.0f, cy, 0.0f,
                              -sy * kCardDepth + 0.023f, -0.017f, (1.0f - cy) * kCardDepth + 0.041f, 1.0f};
    const float aboutX[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, cx, sx, 0.0f, 0.0f, -sx, cx, 0.0f,
                              -0.031f, sx * kCardDepth + 0.027f, (1.0f - cx) * kCardDepth + 0.013f, 1.0f};
    return {Matrix4x4::FromColumnMajor(aboutY), Matrix4x4::FromColumnMajor(aboutX)};
}

// Points the material build of `rs` at `root` and registers there the masked card material. With `nudged`
// the material carries kNudgedModifier.
void RegisterMaskedCardMaterial(RenderServices& rs, const std::filesystem::path& root, bool nudged,
                                Material*& material)
{
    ASSERT_NO_FATAL_FAILURE(PointMaterialBuildAt(rs, root));
    std::ofstream(root / "masked_card_surface.glsl", std::ios::binary | std::ios::trunc) << kMaskedCardSurface;
    MaterialDocument document{};
    document.materialName = nudged ? "BentMaskedCardMoved" : "BentMaskedCard";
    document.lightingModel = "Unlit";
    document.surfaceShader = "masked_card_surface.glsl";
    document.alphaMode = MaterialAlphaMode::Mask;
    document.properties["alphaCutoff"] = 0.5f;
    document.doubleSided = true;
    if (nudged)
    {
        std::ofstream(root / "nudged_modifier.glsl", std::ios::binary | std::ios::trunc) << kNudgedModifier;
        document.vertexModifier = "nudged_modifier.glsl";
    }
    material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), document);
    ASSERT_NE(material, nullptr);
    ASSERT_EQ(material->GetAlphaMode(), MaterialAlphaMode::Mask);
}

// Whether `pipeline` tests depth Equal and is built for `formats`, so a draw that asks for it draws with it.
bool TestsEqualAndIsBuilt(const IDevice& device, GraphicsPipelineId pipeline, const PipelineFormatKey& formats)
{
    const GraphicsPipelineDesc* desc = device.LookupGraphicsPipeline(pipeline);
    return desc && desc->DepthStencil.depthCompareOp == CompareOp::Equal &&
           device.TryGetWarmGraphicsPipeline(pipeline, formats).IsValid();
}

// Compiles and builds the colour pipeline the card's head tests the prepass's coverage with, for the formats of the
// view's last world pass.
void BuildTheEqualPipeline(RenderServices& rs, const Material& card, const MeshGPUEntry& entry, ViewId viewId,
                           GraphicsPipelineId& pipeline)
{
    PipelineVariantCache& variants = rs.Materials().Variants();
    const PipelineFormatKey formats = rs.Views().GetViewWorldColorFormatKey(viewId);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(rs.GetMeshGPURegistry().TryGetDrawableBindings(entry, bindings));
    const VertexAttributeFlags colourFlags = BoundStreamVertexFlags(entry, bindings, card.IgnoresVertexColor());
    // The two programs: the colour head reads the tangent, the prepass's depth layout strips it.
    ASSERT_TRUE(HasFlag(colourFlags, VertexAttributeFlags::HasTangent));
    ASSERT_FALSE(HasFlag(StrippedDepthVertexFlags(colourFlags), VertexAttributeFlags::HasTangent));
    const auto key = variants.EnqueueColorVariantCompileForTesting(
        card, colourFlags, entry.topology,
        WorldEntityColorKeywords(kCardPassKeywords, card.GetVariantKey().materialKeywords, card.GetAlphaMode(),
                                 ReliefDepthSource::PrepassReadable),
        formats.RasterizationSamples, rs.GetFrontFace(), ColorDepthTest::EqualToPrepass);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    ASSERT_TRUE(variants.HasColorVariantForTesting(key));
    pipeline = variants.SnapshotColorVariantForTesting(key).CurrentPipelineId;
    ASSERT_TRUE(variants.EnsureConcreteWarm(card, pipeline, formats)) << "the Equal colour pipeline did not build";
}

// Whether the view's last world pass let the card's head test the prepass's coverage (depth Equal).
bool HeadTestsPrepassCoverage(RenderServices& rs, ViewId viewId, const Material& card)
{
    const ViewRegistry::PerViewResources* perView = rs.Views().FindPerView(viewId);
    if (!perView)
        return false;
    const std::span<const uint64_t> heads = PrepassTestedHeadSetTestAccess::Heads(perView->PrepassTestedHeads);
    for (const WorldDrawBuilder::BatchKey& key : rs.GetEntityBatchKeys(viewId))
    {
        if (key.material == &card)
            return std::binary_search(heads.begin(), heads.end(), MaskHeadId(key.materialIndex, key.meshIndex));
    }
    return false;
}

// One frame of the bent card, with or without the camera prepass. Reads back the depth bits and the colour.
void DrawBentCardFrame(IDevice* device, RenderServices& rs, RenderGraph::RGFrame& frame, uint64_t& frameIndex,
                       ViewId viewId, uint32_t instanceIndex, GPUInstance& instance,
                       std::span<const WorldSubmissionRecord> submissions, bool withPrepass,
                       std::vector<uint32_t>& depthBits, std::vector<uint8_t>& colour)
{
    ASSERT_TRUE(device->BeginFrame());
    frame.BeginFrame(frameIndex);
    rs.BeginWorldDrawFrame();
    rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex) + 1u);
    ++frameIndex;
    SkinPaletteAtlas& atlas = rs.GetSkinPaletteAtlas();
    atlas.BeginFrame(rs.GetPerFrameWritePool(), 2u);
    const std::array<Matrix4x4, 2> bones = BentPose();
    static_assert(sizeof(Matrix4x4) == 16u * sizeof(float));
    SkinPalette palette;
    palette.Write().assign(bones[0].Data(), bones[0].Data() + bones.size() * 16u);
    const PaletteAllocation pose = atlas.Upload(1u, palette, 2u);
    ASSERT_TRUE(pose.valid);
    instance.skinPaletteOffset = pose.OffsetInBones();
    rs.GetGPUScene()->UpdateInstance(instanceIndex, instance);

    rs.SubmitWorldSubmissions(submissions);
    rs.BuildWorldBatchKeys();
    rs.Materials().FinalizeFrameBuffers();
    if (rs.GetGPUScene()->IsDirty())
        rs.GetGPUScene()->FlushGPUBuffers();
    SubmitASun(rs, viewId);

    const uint32_t readable = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferSrc);
    RenderServices::WorldPassTargetsRG targets{};
    targets.Depth = frame.ImportPersistentTexture(
        withPrepass ? "BentMaskedCard.PrepassDepth" : "BentMaskedCard.ColourDepth",
        TargetDesc(TextureFormat::D32_FLOAT, static_cast<uint32_t>(TextureUsage::DepthStencil) | readable));
    targets.Color = frame.ImportPersistentTexture(
        withPrepass ? "BentMaskedCard.PrepassColour" : "BentMaskedCard.ColourColour",
        TargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget) | readable));
    rs.ScheduleGpuSkinningAndRetarget(frame);
    rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
    rs.ScheduleWorldBucketerDispatches(frame);
    if (withPrepass)
    {
        ASSERT_TRUE(rs.AddWorldDepthPrepassForView(frame, viewId, targets.Depth, 0.0f).IsValid());
    }
    const auto world = rs.AddWorldPassForView(frame, viewId, targets, kCardPassKeywords);
    ASSERT_TRUE(world.Pass.IsValid());
    frame.MarkOutput(world.EffectiveColor);
    frame.MarkOutput(targets.Depth);
    const auto depthTicket = RequestTextureReadbackRG(device, frame, targets.Depth, "BentMaskedCard.DepthReadback");
    const auto colourTicket =
        RequestTextureReadbackRG(device, frame, world.EffectiveColor, "BentMaskedCard.ColourReadback");
    ASSERT_TRUE(depthTicket);
    ASSERT_TRUE(colourTicket);
    frame.Execute();
    OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
    device->WaitForIdle();

    const size_t pixels = static_cast<size_t>(kTargetSize) * kTargetSize;
    ViewReadbackResult depthImage{};
    ViewReadbackResult colourImage{};
    ASSERT_TRUE(depthTicket->TryGet(depthImage)) << "the depth readback did not resolve";
    ASSERT_TRUE(colourTicket->TryGet(colourImage)) << "the colour readback did not resolve";
    ASSERT_EQ(depthImage.pixels.size(), pixels * sizeof(uint32_t));
    ASSERT_EQ(colourImage.pixels.size(), pixels * 4u);
    depthBits.resize(pixels);
    std::memcpy(depthBits.data(), depthImage.pixels.data(), depthImage.pixels.size());
    colour = std::move(colourImage.pixels);
    device->Present();
}

// Draws the bent card with the prepass until a frame on the Equal pipeline reads back the same as the frame before,
// and counts in that frame the pixels the prepass wrote and the colour pass did not draw.
void DrawBentCard(IDevice* device, bool eightInfluences, bool nudged, PrepassCoverage& coverage)
{
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    ASSERT_NE(rs.GetGPUScene(), nullptr);
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_bent_masked_card"));
    Material* material = nullptr;
    ASSERT_NO_FATAL_FAILURE(RegisterMaskedCardMaterial(rs, root.Path(), nudged, material));

    const Mesh mesh = BentCard(eightInfluences);
    const MeshGPUHandle meshHandle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
    const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);
    ASSERT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasJoints));
    ASSERT_EQ(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasJoints1), eightInfluences);

    // An off-axis camera 1.9 units in front of the card, so the depth changes across every triangle.
    const CameraId cameraId = rs.Views().AllocateCamera("BentMaskedCard.Camera");
    const Mathematics::Vector3 eye(0.35f, 0.3f, kCardDepth - 1.9f);
    const Matrix4x4 view = Mathematics::MakeLookAtLH(eye, Mathematics::Vector3(0.0f, 0.0f, kCardDepth),
                                                     Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    const Matrix4x4 proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0471976f, 1.0f, 0.1f, 100.0f);
    CameraData camera{};
    camera.view = view;
    camera.proj = proj;
    camera.viewProj = proj * view;
    camera.viewRel = view;
    camera.viewProjRel = camera.viewProj;
    camera.cameraPos = Mathematics::Vector4(eye.x, eye.y, eye.z, 0.0f);
    rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 100.0f});
    const ViewId viewId = rs.Views().AllocateView("BentMaskedCard.View", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    rs.Views().SetViewWorldId(viewId, kWorldId);
    // Alpha 0 marks a pixel that no colour draw wrote; depth 0 a pixel that no draw wrote a depth to.
    ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearColorValue.a = 0.0f;
    clear.clearDepth = true;
    clear.clearDepthValue = 0.0f;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

    GPUInstance instance{};
    instance.transform = Matrix4x4::Identity();
    instance.prevTransform = instance.transform;
    instance.normalMatrixCol0 = Vector3(1.0f, 0.0f, 0.0f);
    instance.normalMatrixCol1 = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    instance.normalMatrixCol2 = Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    instance.renderLayerMask = 1u;
    instance.meshIndex = entry->gpuMeshIndex;
    instance.materialIndex = material->GetGpuSceneMaterialIndex();
    instance.flags =
        DepthClassInstanceFlagBits(rs.Materials().GetMaterialDepthClass(material->GetGpuSceneMaterialIndex())) |
        (PackWorldKey16(kWorldId) << 16);
    instance.boundingCenter = Vector3(0.0f, 0.0f, kCardDepth);
    instance.boundingRadius = 2.0f;
    const uint32_t instanceIndex = rs.GetGPUScene()->AddInstance(instance);
    const std::array<WorldSubmissionRecord, 1> submissions{
        WorldSubmissionRecord{viewId, meshHandle, material, instanceIndex, RenderLayerMask::Default(), 0u}};

    RenderGraph::Test::FramePools pools(device, RenderGraph::Test::FramePools::kDefaultRingSlots, kRingSlotBytes);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    uint64_t frameIndex = 0;
    std::vector<uint32_t> depthBits;
    std::vector<uint8_t> colour;
    // The first frame declares the view's formats; the Equal pipeline is built before any counted frame.
    ASSERT_NO_FATAL_FAILURE(DrawBentCardFrame(device, rs, frame, frameIndex, viewId, instanceIndex, instance,
                                              submissions, false, depthBits, colour));
    GraphicsPipelineId equalPipeline{};
    ASSERT_NO_FATAL_FAILURE(BuildTheEqualPipeline(rs, *material, *entry, viewId, equalPipeline));

    std::vector<uint32_t> lastDepthBits;
    std::vector<uint8_t> lastColour;
    bool counted = false;
    for (int attempt = 0; attempt < kMaxFrames && !counted; ++attempt)
    {
        ASSERT_NO_FATAL_FAILURE(DrawBentCardFrame(device, rs, frame, frameIndex, viewId, instanceIndex, instance,
                                                  submissions, true, depthBits, colour));
        const bool onEqual =
            TestsEqualAndIsBuilt(*device, equalPipeline, rs.Views().GetViewWorldColorFormatKey(viewId)) &&
            HeadTestsPrepassCoverage(rs, viewId, *material);
        const bool settled = depthBits == lastDepthBits && colour == lastColour &&
                             std::any_of(depthBits.begin(), depthBits.end(), [](uint32_t bits) { return bits != 0u; });
        counted = onEqual && settled;
        lastDepthBits = depthBits;
        lastColour = colour;
    }
    ASSERT_TRUE(counted) << "the card's head did not draw on its Equal pipeline, or its frame did not settle, in "
                         << kMaxFrames << " frames";

    for (size_t pixel = 0; pixel < depthBits.size(); ++pixel)
    {
        if (depthBits[pixel] == 0u)
            continue;
        ++coverage.PrepassPixels;
        coverage.Dropped += colour[pixel * 4u + 3u] == 0u ? 1u : 0u;
    }
    rs.Shutdown();
}

} // namespace

// A normal map on a bone turned 90 degrees about the surface normal lights as on a node turned the same way. The
// unturned draw is the control: the node's turn moves the encoded normal, so the frame reaches the colour.
TEST(SkinnedTangentFrame, ANormalMapOnATurnedBoneLightsAsOnATurnedNode)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    for (const bool eightInfluences : {false, true})
    {
        SCOPED_TRACE(eightInfluences ? "eight influences" : "four influences");
        Texel unturned{};
        Texel byBone{};
        Texel byNode{};
        DrawTangentFrame(device.get(), eightInfluences, Turn::None, unturned);
        if (HasFatalFailure())
            break;
        DrawTangentFrame(device.get(), eightInfluences, Turn::Bone, byBone);
        if (HasFatalFailure())
            break;
        DrawTangentFrame(device.get(), eightInfluences, Turn::Node, byNode);
        if (HasFatalFailure())
            break;
        EXPECT_GE(LargestChannelDifference(byNode, unturned), kTurnedMinimum)
            << "the node's turn did not move the encoded normal: the draw has no tangent frame";
        EXPECT_LE(LargestChannelDifference(byBone, byNode), kSameTolerance)
            << "bone (" << byBone[0] << ", " << byBone[1] << ", " << byBone[2] << ") node (" << byNode[0] << ", "
            << byNode[1] << ", " << byNode[2] << ")";
    }
    device->Shutdown();
}

// A Mask card bent over two bones and seen at an angle draws its colour, at depth Equal, on every pixel its prepass
// wrote, with four and eight influences: the prepass skins on the program without the tangent and the colour pass on
// the program with it. The control moves only the colour program's vertices by eight units in the last place (both
// heads then read the tangent): the same count then finds pixels without colour, so it sees a millionth of a move.
TEST(SkinnedTangentFrame, ABentMaskedCardDrawsEveryPixelItsPrepassWrote)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    for (const bool eightInfluences : {false, true})
    {
        SCOPED_TRACE(eightInfluences ? "eight influences" : "four influences");
        PrepassCoverage coverage{};
        DrawBentCard(device.get(), eightInfluences, false, coverage);
        if (HasFatalFailure())
            break;
        EXPECT_GE(coverage.PrepassPixels, kMinCardPixels) << "the prepass wrote too little of the card";
        EXPECT_EQ(coverage.Dropped, 0u) << coverage.Dropped << " of the " << coverage.PrepassPixels
                                        << " pixels the prepass wrote have no colour";
    }
    if (!HasFatalFailure())
    {
        PrepassCoverage moved{};
        DrawBentCard(device.get(), false, true, moved);
        EXPECT_GE(moved.PrepassPixels, kMinCardPixels) << "the moved card's prepass wrote too little of it";
        EXPECT_GT(moved.Dropped, 0u) << "a card moved by eight units in the last place kept all " << moved.PrepassPixels
                                     << " pixels: the count cannot see a position that differs by a millionth";
    }
    device->Shutdown();
}
