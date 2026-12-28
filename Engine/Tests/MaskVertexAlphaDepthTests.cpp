// An alpha-masked surface whose opacity comes from vertex alpha must be cut the
// same way by the depth passes and by the colour pass.
//
// The colour pass discards a Mask fragment whose opacity (albedo alpha x base
// colour alpha x vertex alpha) is below the cutoff. When a depth pass decides
// the same coverage without the vertex alpha, it keeps those fragments: the
// prepass writes the surface's depth over the area the colour pass then
// discards, the surface behind it fails the depth test there, and the user sees
// a hole in the clear colour; the shadow passes cast the cut-out area's shadow.
//
// The rendered tests draw that case through the engine's own world path: a
// real Mask material and mesh, the GPU scatter, the depth prepass the depth
// recorder records, and a depth readback. One draws a material that reads the
// vertex alpha, the other one that ignores vertex colour, whose depth draw must
// leave the cut-out area covered as its colour pass does. The rule test pins
// which depth draws read the colour stream, so the cost stays on the draws whose
// coverage needs it. The range test draws two meshes of one pool group under one
// material through the same path and counts the prepass's draws of their range.
// The order tests draw Mask cards and an opaque wall, or a terrain-like prepass
// head, through the same path: the prepass and its recover pass draw the wall
// first, the depth does not depend on that order, and the early depth test then
// rejects card fragments behind the wall before they run.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/QueryPool.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Types/Fnv1a.h"

#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

namespace
{

constexpr uint32_t kTargetSize = 64u;
constexpr uint64_t kWorldId = 11u;
// Reverse-Z depth under the identity camera: NDC z is the world z, and the
// larger value is the nearer surface. The masked card sits in front of the floor.
constexpr float kCardDepth = 0.75f;
constexpr float kFloorDepth = 0.25f;
constexpr float kDepthTolerance = 1e-3f;
// Pixels well inside each region: the card's vertex-alpha-0 half, its
// vertex-alpha-1 half, and the floor outside the card.
constexpr uint32_t kCutOutX = kTargetSize / 4u;
constexpr uint32_t kKeptX = kTargetSize * 3u / 4u;
constexpr uint32_t kCentreY = kTargetSize / 2u;
constexpr uint32_t kFloorX = 1u;
// The prepass variant of a material compiles on the first frame that draws it
// and publishes at the next frame begin; a few frames cover both materials.
constexpr int kMaxFrames = 8;

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 65536) {}
};

TextureDesc TargetDesc(TextureFormat format, uint32_t usage, uint32_t size)
{
    TextureDesc desc{};
    desc.width = size;
    desc.height = size;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = usage;
    return desc;
}

Vertex MakeVertex(float x, float y, float z)
{
    Vertex v{};
    v.Position[0] = x;
    v.Position[1] = y;
    v.Position[2] = z;
    v.Normal[2] = -1.0f; // faces the camera, which looks down +Z
    return v;
}

// One axis-aligned rectangle at depth z, appended as two triangles.
void AppendRectangle(Mesh& mesh, float x0, float y0, float x1, float y1, float z)
{
    const uint32_t base = static_cast<uint32_t>(mesh.Vertices.size());
    mesh.Vertices.push_back(MakeVertex(x0, y0, z));
    mesh.Vertices.push_back(MakeVertex(x1, y0, z));
    mesh.Vertices.push_back(MakeVertex(x1, y1, z));
    mesh.Vertices.push_back(MakeVertex(x0, y1, z));
    for (const uint32_t index : {0u, 1u, 2u, 0u, 2u, 3u})
        mesh.Indices.push_back(base + index);
}

void SetBounds(Mesh& mesh)
{
    for (int axis = 0; axis < 3; ++axis)
    {
        mesh.MinBounds[axis] = mesh.Vertices[0].Position[axis];
        mesh.MaxBounds[axis] = mesh.Vertices[0].Position[axis];
        for (const Vertex& v : mesh.Vertices)
        {
            mesh.MinBounds[axis] = std::min(mesh.MinBounds[axis], v.Position[axis]);
            mesh.MaxBounds[axis] = std::max(mesh.MaxBounds[axis], v.Position[axis]);
        }
    }
}

// The masked card: its left half carries vertex alpha 0 and its right half
// vertex alpha 1, each half its own rectangle so no interpolation crosses the
// cut. White RGB, so only the alpha differs.
Mesh MakeCardMesh()
{
    Mesh mesh{};
    mesh.Name = "VertexAlphaCard";
    AppendRectangle(mesh, -0.8f, -0.8f, 0.0f, 0.8f, kCardDepth);
    AppendRectangle(mesh, 0.0f, -0.8f, 0.8f, 0.8f, kCardDepth);
    for (size_t i = 0; i < mesh.Vertices.size(); ++i)
    {
        const float alpha = i < 4 ? 0.0f : 1.0f;
        mesh.Color0.insert(mesh.Color0.end(), {1.0f, 1.0f, 1.0f, alpha});
    }
    SetBounds(mesh);
    return mesh;
}

// The opaque floor behind the card, covering the whole target.
Mesh MakeFloorMesh()
{
    Mesh mesh{};
    mesh.Name = "Floor";
    AppendRectangle(mesh, -1.0f, -1.0f, 1.0f, 1.0f, kFloorDepth);
    SetBounds(mesh);
    return mesh;
}

MaterialDocument StandardDocument(const char* name, MaterialAlphaMode alphaMode)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = alphaMode;
    doc.doubleSided = true;
    if (alphaMode == MaterialAlphaMode::Mask)
        doc.properties["alphaCutoff"] = 0.5f;
    return doc;
}

uint32_t AddInstance(RenderServices& rs, const MeshGPUEntry& entry, const Material& material,
                     const Mesh& mesh)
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
                         rs.Materials().GetMaterialDepthClass(material.GetGpuSceneMaterialIndex())) |
                     (PackWorldKey16(kWorldId) << 16);
    instance.lodBias = 0.0f;
    instance.boundingCenter = Vector3((mesh.MinBounds[0] + mesh.MaxBounds[0]) * 0.5f,
                                      (mesh.MinBounds[1] + mesh.MaxBounds[1]) * 0.5f,
                                      (mesh.MinBounds[2] + mesh.MaxBounds[2]) * 0.5f);
    instance.boundingRadius = 1.5f;
    return rs.GetGPUScene()->AddInstance(instance);
}

// The depth at texel (x, y) of a D32 readback `width` texels wide, or -1 outside it.
float DepthAt(std::span<const uint8_t> pixels, uint32_t width, uint32_t x, uint32_t y)
{
    float depth = -1.0f;
    const size_t offset = (static_cast<size_t>(y) * width + x) * sizeof(float);
    if (offset + sizeof(float) <= pixels.size())
        std::memcpy(&depth, pixels.data() + offset, sizeof(float));
    return depth;
}

float DepthAt(const ViewReadbackResult& result, uint32_t x, uint32_t y)
{
    return DepthAt(result.pixels, result.width, x, y);
}

// Draws the card, with the material `cardDocument` describes, over the opaque
// floor through the world path's depth prepass, and reads back the depth where
// the card's vertex alpha is 0. Frames repeat until the floor and the card's
// vertex-alpha-1 half both reach the depth target, so a variant still compiling
// cannot pass for a cut-out.
void DrawTheCardOverTheFloor(IDevice* device, const MaterialDocument& cardDocument, float& cutOutDepth)
{
    const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    ASSERT_NE(rs.GetGPUScene(), nullptr);

    const std::filesystem::path cacheRoot =
        std::filesystem::temp_directory_path() / ("ge_mask_vertex_alpha_" + GUID::Generate().ToString());
    MaterialBuildContext context{};
    context.AdapterShaderDir = shaderDir;
    context.CacheRoot = cacheRoot / "Shaders";
    context.IncludeDirs = {shaderDir};
    rs.Materials().SetMaterialBuildContext(context);

    Material* card = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), cardDocument);
    Material* floor = rs.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), StandardDocument("OpaqueFloor", MaterialAlphaMode::Opaque));
    ASSERT_NE(card, nullptr);
    ASSERT_NE(floor, nullptr);
    ASSERT_EQ(card->GetAlphaMode(), MaterialAlphaMode::Mask) << "the card material must stay masked";
    ASSERT_EQ(card->IgnoresVertexColor(), cardDocument.ignoreVertexColor);

    const Mesh cardMesh = MakeCardMesh();
    const Mesh floorMesh = MakeFloorMesh();
    const MeshGPUHandle cardHandle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, cardMesh);
    const MeshGPUHandle floorHandle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, floorMesh);
    const MeshGPUEntry* cardEntry = rs.GetMeshGPURegistry().Find(cardHandle);
    const MeshGPUEntry* floorEntry = rs.GetMeshGPURegistry().Find(floorHandle);
    ASSERT_NE(cardEntry, nullptr);
    ASSERT_NE(floorEntry, nullptr);
    ASSERT_TRUE(HasFlag(cardEntry->vertexFlags, VertexAttributeFlags::HasColor))
        << "the card must upload its vertex colour stream";

    const CameraId cameraId = rs.Views().AllocateCamera("MaskVertexAlpha.Camera");
    CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj = Mathematics::Matrix4x4::Identity();
    camera.viewProj = Mathematics::Matrix4x4::Identity();
    rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("MaskVertexAlpha.View", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());
    rs.Views().SetViewWorldId(viewId, kWorldId);
    ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearColorValue.a = 1.0f;
    clear.clearDepth = true;
    clear.clearDepthValue = 0.0f;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

    const uint32_t cardInstance = AddInstance(rs, *cardEntry, *card, cardMesh);
    const uint32_t floorInstance = AddInstance(rs, *floorEntry, *floor, floorMesh);
    std::array<WorldSubmissionRecord, 2> submissions{};
    submissions[0] = {viewId, cardHandle, card, cardInstance, RenderLayerMask::Default(), 0u};
    submissions[1] = {viewId, floorHandle, floor, floorInstance, RenderLayerMask::Default(), 0u};

    FramePools pools(device);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    std::optional<ViewReadbackResult> settled;
    for (int frameIndex = 0; frameIndex < kMaxFrames && !settled; ++frameIndex)
    {
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        rs.BeginWorldDrawFrame();
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
        rs.BuildWorldBatchKeys();
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();

        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "MaskVertexAlpha.Depth",
            TargetDesc(TextureFormat::D32_FLOAT,
                       static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource), kTargetSize));

        rs.ScheduleGpuSkinningAndRetarget(frame);
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        rs.ScheduleWorldBucketerDispatches(frame);
        const RenderGraph::RGPass prepass = rs.AddWorldDepthPrepassForView(frame, viewId, depth, 0.0f);
        ASSERT_TRUE(prepass.IsValid());
        // No world pass is declared, so the depth read back is the prepass's alone and no other draw binds the
        // colour stream it must bind itself. The view records no world-pass keywords this frame: the heads
        // still fetch their instances through the instanced path.
        frame.MarkOutput(depth);

        const auto ticket = RequestTextureReadbackRG(device, frame, depth, "MaskVertexAlpha.DepthReadback");
        ASSERT_TRUE(ticket);
        frame.Execute();
        OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
        device->WaitForIdle();

        ViewReadbackResult result{};
        ASSERT_TRUE(ticket->TryGet(result)) << "the depth readback did not resolve";
        ASSERT_EQ(result.width, kTargetSize);
        ASSERT_EQ(result.pixels.size(), static_cast<size_t>(kTargetSize) * kTargetSize * sizeof(float));
        const bool floorDrawn = std::abs(DepthAt(result, kFloorX, kCentreY) - kFloorDepth) < kDepthTolerance;
        const bool cardDrawn = std::abs(DepthAt(result, kKeptX, kCentreY) - kCardDepth) < kDepthTolerance;
        if (floorDrawn && cardDrawn)
            settled = std::move(result);
    }

    ASSERT_TRUE(settled.has_value())
        << "the floor and the kept half of the card never both reached the depth target in " << kMaxFrames
        << " frames: the scene did not draw, so the cut-out cannot be judged";
    cutOutDepth = DepthAt(*settled, kCutOutX, kCentreY);

    rs.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(cacheRoot, ec);
}

// One half of the floor. Two halves have one vertex layout, so the mesh pool
// puts them in one group.
Mesh MakeFloorHalfMesh(const char* name, float x0, float x1)
{
    Mesh mesh{};
    mesh.Name = name;
    AppendRectangle(mesh, x0, -1.0f, x1, 1.0f, kFloorDepth);
    SetBounds(mesh);
    return mesh;
}

// The number of oldest entries the mesh-draw diagnostics ring drops when it is
// full (RenderServicesDetail.cpp). One frame of these scenes adds fewer.
constexpr size_t kDiagnosticsRingDrop = 128u;

// The material index of each depth draw entry with `reason` ("issued", or the reason of a skip) for
// `viewId` among the ring entries added after the ring held `ringBefore` entries, in record order.
std::vector<uint32_t> DepthDrawMaterialsSince(const RenderServices& rs, size_t ringBefore, ViewId viewId,
                                              std::string_view reason)
{
    const std::vector<RenderServices::MeshDrawDiagnostic> ring = rs.GetRecentMeshDrawDiagnostics();
    const size_t first = ring.size() >= ringBefore ? ringBefore : ringBefore - kDiagnosticsRingDrop;
    std::vector<uint32_t> materials;
    for (size_t i = first; i < ring.size(); ++i)
    {
        const RenderServices::MeshDrawDiagnostic& d = ring[i];
        if (d.pass == "depth" && d.reason == reason && d.viewId == static_cast<uint32_t>(viewId))
            materials.push_back(d.materialIndex);
    }
    return materials;
}

// The indirect-count tally of the frame that drew the halves, and of the frame after it, which records no pass.
struct HalvesIndirectSlots
{
    IndirectSlotStats::Frame drawnFrame;
    IndirectSlotStats::Frame emptyFrame;
    uint32_t                                viewId = 0;
};

// Draws the two floor halves under one opaque material through the world path's
// depth prepass until both reach the depth target. `issuedDepthDraws` gets the
// depth draws that frame issued for the view.
void DrawTwoFloorHalvesUnderOneMaterial(IDevice* device, size_t& issuedDepthDraws, HalvesIndirectSlots& slots)
{
    const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    ASSERT_NE(rs.GetGPUScene(), nullptr);
    rs.GetDrawStreamBuilder()->IndirectSlots().StartCounting();

    const std::filesystem::path cacheRoot =
        std::filesystem::temp_directory_path() / ("ge_mask_vertex_alpha_" + GUID::Generate().ToString());
    MaterialBuildContext context{};
    context.AdapterShaderDir = shaderDir;
    context.CacheRoot = cacheRoot / "Shaders";
    context.IncludeDirs = {shaderDir};
    rs.Materials().SetMaterialBuildContext(context);

    Material* floor = rs.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), StandardDocument("OpaqueFloor", MaterialAlphaMode::Opaque));
    ASSERT_NE(floor, nullptr);
    const Mesh leftMesh = MakeFloorHalfMesh("FloorLeft", -1.0f, 0.0f);
    const Mesh rightMesh = MakeFloorHalfMesh("FloorRight", 0.0f, 1.0f);
    const MeshGPUHandle leftHandle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, leftMesh);
    const MeshGPUHandle rightHandle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, rightMesh);
    const MeshGPUEntry* leftEntry = rs.GetMeshGPURegistry().Find(leftHandle);
    const MeshGPUEntry* rightEntry = rs.GetMeshGPURegistry().Find(rightHandle);
    ASSERT_NE(leftEntry, nullptr);
    ASSERT_NE(rightEntry, nullptr);

    const CameraId cameraId = rs.Views().AllocateCamera("MaskVertexAlpha.HalvesCamera");
    CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj = Mathematics::Matrix4x4::Identity();
    camera.viewProj = Mathematics::Matrix4x4::Identity();
    rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("MaskVertexAlpha.HalvesView", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());
    rs.Views().SetViewWorldId(viewId, kWorldId);
    ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearColorValue.a = 1.0f;
    clear.clearDepth = true;
    clear.clearDepthValue = 0.0f;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

    const uint32_t leftInstance = AddInstance(rs, *leftEntry, *floor, leftMesh);
    const uint32_t rightInstance = AddInstance(rs, *rightEntry, *floor, rightMesh);
    std::array<WorldSubmissionRecord, 2> submissions{};
    submissions[0] = {viewId, leftHandle, floor, leftInstance, RenderLayerMask::Default(), 0u};
    submissions[1] = {viewId, rightHandle, floor, rightInstance, RenderLayerMask::Default(), 0u};

    FramePools pools(device);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    bool settled = false;
    for (int frameIndex = 0; frameIndex < kMaxFrames && !settled; ++frameIndex)
    {
        const size_t ringBefore = rs.GetRecentMeshDrawDiagnostics().size();
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        rs.BeginWorldDrawFrame();
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
        rs.BuildWorldBatchKeys();
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();

        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "MaskVertexAlpha.HalvesDepth",
            TargetDesc(TextureFormat::D32_FLOAT,
                       static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource), kTargetSize));
        rs.ScheduleGpuSkinningAndRetarget(frame);
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        rs.ScheduleWorldBucketerDispatches(frame);
        const RenderGraph::RGPass prepass = rs.AddWorldDepthPrepassForView(frame, viewId, depth, 0.0f);
        ASSERT_TRUE(prepass.IsValid());
        frame.MarkOutput(depth);

        const auto ticket = RequestTextureReadbackRG(device, frame, depth, "MaskVertexAlpha.HalvesReadback");
        ASSERT_TRUE(ticket);
        frame.Execute();
        OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
        device->WaitForIdle();

        ViewReadbackResult result{};
        ASSERT_TRUE(ticket->TryGet(result)) << "the depth readback did not resolve";
        settled = std::abs(DepthAt(result, kCutOutX, kCentreY) - kFloorDepth) < kDepthTolerance &&
                  std::abs(DepthAt(result, kKeptX, kCentreY) - kFloorDepth) < kDepthTolerance;
        if (settled)
        {
            issuedDepthDraws = DepthDrawMaterialsSince(rs, ringBefore, viewId, "issued").size();
            // The next app frame's start ends this one; a frame that records no pass ends empty.
            rs.BeginWorldDrawFrame();
            slots.drawnFrame = rs.GetDrawStreamBuilder()->IndirectSlots().Read();
            slots.viewId     = static_cast<uint32_t>(viewId);
            rs.BeginWorldDrawFrame();
            slots.emptyFrame = rs.GetDrawStreamBuilder()->IndirectSlots().Read();
        }
    }

    ASSERT_TRUE(settled) << "the two floor halves never both reached the depth target in " << kMaxFrames
                         << " frames: the scene did not draw, so its draws cannot be counted";
    rs.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(cacheRoot, ec);
}

// The order scenes' target. The test GPU rejects fragments of a discarding head early only by a coarse
// depth cull: at 64 texels it rejects none of them, at 512 texels about four in ten.
constexpr uint32_t kOrderTargetSize = 512u;

// One rectangle of an order scene, with a material of its own, over the full height of the target.
struct OrderLayer
{
    const char* Name;
    MaterialAlphaMode AlphaMode;
    float X0;
    float X1;
    float Depth;
    // The left half carries vertex alpha 0, which the alpha test of a Mask material cuts away.
    bool CutLeftHalf = false;
    // The layer draws as a forward producer's camera prepass head, as the terrain does, not as an entity.
    bool PrepassHead = false;
};

// What the camera prepass did in the first frame that drew every layer.
struct OrderSceneResult
{
    std::vector<uint32_t> LayerMaterials;  // the material index of each layer
    std::vector<uint32_t> IssuedMaterials; // the material index of each issued depth draw, in record order
    // The material index of each entity key that the recover pass records, in record order. No instance is
    // recovered, so the pass reaches each key's range lookup and finds no range.
    std::vector<uint32_t> RecoverMaterials;
    std::vector<uint8_t> Depth; // the depth target of that frame
    // The prepass's fragment shader runs in a later frame of the same scene; set when the device measured them.
    std::optional<uint64_t> FragmentRuns;
};

// The push-constant block of adapter_vertex.glsl's non-instanced path: a column-major mat4 and four vec4.
struct HeadPushConstants
{
    Matrix4x4 ModelMatrix = Matrix4x4::Identity();
    Vector4 NormalColumn0{1.0f, 0.0f, 0.0f, 0.0f};
    Vector4 NormalColumn1{0.0f, 1.0f, 0.0f, 0.0f};
    Vector4 NormalColumn2{0.0f, 0.0f, 1.0f, 0.0f};
    Vector4 Extra{}; // x = the material's row index, as uint bits
};
static_assert(sizeof(HeadPushConstants) == 128, "must match adapter_vertex.glsl's PC block");

// A layer that a forward producer draws in the camera prepass, with the push constants its draw points to.
struct PrepassHeadLayer
{
    const Material* LayerMaterial = nullptr;
    MeshGPUHandle Mesh{};
    HeadPushConstants PushConstants{};
};

// Emits the colour draw of `head` with its camera prepass head, built as a terrain's head is: the material's
// depth variant with no fragment stage, over the mesh's core stream. False while the variant or its pipeline
// for the view's prepass is not built: the prepass then does not draw the layer.
bool EmitPrepassHead(RenderServices& rs, ViewId viewId, const PrepassHeadLayer& head)
{
    const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(head.Mesh);
    MeshGPUEntryBindings bindings{};
    if (!entry || !rs.GetMeshGPURegistry().TryGetDrawableBindings(*entry, bindings))
        return false;
    const MaterialKeyword keywords =
        ChooseDepthHeadPipeline(ForwardProducerPrepassKeywords(rs.GetWorldPassKeywords(viewId)),
                                DepthPassType::Prepass, /*alphaTest=*/false, /*vertexModified=*/false,
                                /*sharedDepthOffered=*/false, /*writesReliefDepth=*/false, /*shadesAlongRay=*/false)
            .Keywords;
    const VertexAttributeFlags vertexFlags =
        StrippedDepthVertexFlags(BoundStreamVertexFlags(*entry, bindings, /*ignoreVertexColor=*/true));
    PipelineVariantCache& variants = rs.Materials().Variants();
    const PipelineVariantCache::VariantServeUnit* variant = variants.FindOrRequestPrepassVariant(
        *head.LayerMaterial, vertexFlags, entry->topology, keywords, rs.GetFrontFace());
    if (!variant ||
        !variants.EnsureConcreteWarm(*head.LayerMaterial, variant->PipelineId, rs.Views().GetViewPrepassFormatKey(viewId)))
        return false;

    DrawCommand draw{};
    draw.Material = head.LayerMaterial;
    draw.InternedPipeline = variant->PipelineId;
    draw.PipelineMeta = variant->VariantMeta.get();
    draw.PipelineSetCount = static_cast<uint32_t>(variant->SetLayouts.size());
    draw.PassKeywords = keywords;
    draw.VertexFlags = vertexFlags;
    draw.Geometry.AltGeom = {bindings.coreVB, bindings.indexBuffer, static_cast<IndexType>(entry->indexType)};
    draw.IndexCount = entry->indexCount;
    draw.FirstIndex = entry->firstIndex;
    draw.VertexOffset = static_cast<int32_t>(entry->vertexOffset);
    draw.InstanceCount = 1;
    draw.Bindings.PushConstants = std::as_bytes(std::span<const HeadPushConstants>(&head.PushConstants, 1));
    rs.EmitForwardCommand(viewId, draw, ForwardDrawDepth::Prepass, &draw);
    return true;
}

Mesh MakeLayerMesh(const OrderLayer& layer)
{
    Mesh mesh{};
    mesh.Name = layer.Name;
    const float middle = (layer.X0 + layer.X1) * 0.5f;
    AppendRectangle(mesh, layer.X0, -1.0f, middle, 1.0f, layer.Depth);
    AppendRectangle(mesh, middle, -1.0f, layer.X1, 1.0f, layer.Depth);
    for (size_t i = 0; i < mesh.Vertices.size(); ++i)
    {
        const float alpha = layer.CutLeftHalf && i < 4 ? 0.0f : 1.0f;
        mesh.Color0.insert(mesh.Color0.end(), {1.0f, 1.0f, 1.0f, alpha});
    }
    SetBounds(mesh);
    return mesh;
}

bool EveryLayerIssued(std::span<const uint32_t> layerMaterials, std::span<const uint32_t> issued)
{
    return std::all_of(layerMaterials.begin(), layerMaterials.end(), [&](uint32_t material)
                       { return std::find(issued.begin(), issued.end(), material) != issued.end(); });
}

// Draws `layers` through the world path's depth prepass and its recover pass. The materials register in
// layer order, so their material indices rise in that order. Frames repeat until one frame draws every
// layer; two more frames of the same scene then resolve the prepass's pipeline statistics.
void DrawOrderScene(IDevice* device, std::span<const OrderLayer> layers, OrderSceneResult& out)
{
    const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device));
    ASSERT_NE(rs.GetGPUScene(), nullptr);

    const std::filesystem::path cacheRoot =
        std::filesystem::temp_directory_path() / ("ge_prepass_order_" + GUID::Generate().ToString());
    MaterialBuildContext context{};
    context.AdapterShaderDir = shaderDir;
    context.CacheRoot = cacheRoot / "Shaders";
    context.IncludeDirs = {shaderDir};
    rs.Materials().SetMaterialBuildContext(context);

    const CameraId cameraId = rs.Views().AllocateCamera("PrepassOrder.Camera");
    CameraData camera{};
    camera.view = Mathematics::Matrix4x4::Identity();
    camera.proj = Mathematics::Matrix4x4::Identity();
    camera.viewProj = Mathematics::Matrix4x4::Identity();
    rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("PrepassOrder.View", cameraId);
    rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());
    rs.Views().SetViewWorldId(viewId, kWorldId);
    ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearColorValue.a = 1.0f;
    clear.clearDepth = true;
    clear.clearDepthValue = 0.0f;
    rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

    std::vector<WorldSubmissionRecord> submissions;
    std::vector<uint32_t> entityMaterials;
    std::vector<PrepassHeadLayer> heads;
    heads.reserve(layers.size()); // each emitted head points to its layer's push constants
    out.LayerMaterials.clear();
    for (const OrderLayer& layer : layers)
    {
        Material* material =
            rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), StandardDocument(layer.Name, layer.AlphaMode));
        ASSERT_NE(material, nullptr);
        ASSERT_EQ(material->GetAlphaMode(), layer.AlphaMode) << layer.Name << " must keep its alpha mode";
        const Mesh mesh = MakeLayerMesh(layer);
        const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
        const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(handle);
        ASSERT_NE(entry, nullptr);
        const uint32_t materialIndex = material->GetGpuSceneMaterialIndex();
        out.LayerMaterials.push_back(materialIndex);
        if (layer.PrepassHead)
        {
            PrepassHeadLayer& head = heads.emplace_back();
            head.LayerMaterial = material;
            head.Mesh = handle;
            std::memcpy(&head.PushConstants.Extra.x, &materialIndex, sizeof(materialIndex));
            continue;
        }
        const uint32_t instance = AddInstance(rs, *entry, *material, mesh);
        submissions.push_back({viewId, handle, material, instance, RenderLayerMask::Default(), 0u});
        entityMaterials.push_back(materialIndex);
    }
    // The producers emit in BuildWorldBatchKeys, as the terrain's producer does.
    size_t headsEmitted = 0;
    ScopedSubscription headEmit = rs.RegisterForwardEmit(
        [&](ForwardEmitContext& ctx)
        {
            for (const PrepassHeadLayer& head : heads)
                headsEmitted += ctx.ViewId == viewId && EmitPrepassHead(*ctx.Services, ctx.ViewId, head) ? 1u : 0u;
        });

    FramePools pools(device);
    RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);
    frame.SetPipelineStatisticsEnabled(true);
    std::optional<int> settledFrame;
    std::string prepassName;
    constexpr int kResolveFrames = 2;
    for (int frameIndex = 0; settledFrame ? frameIndex <= *settledFrame + kResolveFrames : frameIndex < kMaxFrames;
         ++frameIndex)
    {
        const size_t ringBefore = rs.GetRecentMeshDrawDiagnostics().size();
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        rs.BeginWorldDrawFrame();
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
        headsEmitted = 0;
        rs.BuildWorldBatchKeys();
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();

        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "PrepassOrder.Depth",
            TargetDesc(TextureFormat::D32_FLOAT,
                       static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource), kOrderTargetSize));
        rs.ScheduleGpuSkinningAndRetarget(frame);
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        rs.ScheduleWorldBucketerDispatches(frame);
        const RenderGraph::RGPass prepass = rs.AddWorldDepthPrepassForView(frame, viewId, depth, 0.0f);
        ASSERT_TRUE(prepass.IsValid());
        prepassName = frame.Graph().PassName(prepass.Id);
        ASSERT_TRUE(rs.AddWorldDepthRecoverPassForView(frame, viewId, depth).IsValid());
        frame.MarkOutput(depth);

        const auto ticket = RequestTextureReadbackRG(device, frame, depth, "PrepassOrder.DepthReadback");
        ASSERT_TRUE(ticket);
        frame.Execute();
        OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
        device->WaitForIdle();
        device->GetQueryPool()->BeginFrame(device->GetFrameIndex());

        ViewReadbackResult result{};
        ASSERT_TRUE(ticket->TryGet(result)) << "the depth readback did not resolve";
        const std::vector<uint32_t> issued = DepthDrawMaterialsSince(rs, ringBefore, viewId, "issued");
        if (!settledFrame && EveryLayerIssued(entityMaterials, issued) && headsEmitted == heads.size())
        {
            settledFrame = frameIndex;
            out.IssuedMaterials = issued;
            // The prepass issued every key in this frame, so each range miss is the recover pass's.
            out.RecoverMaterials = DepthDrawMaterialsSince(rs, ringBefore, viewId, "draw-range-invalid");
            out.Depth = std::move(result.pixels);
        }
    }
    ASSERT_TRUE(settledFrame.has_value()) << "no frame in " << kMaxFrames
                                          << " drew every layer: the scene cannot be judged";

    const RenderGraph::RGFrame::RGProfilingSnapshot profiling = frame.LastFrameProfiling();
    for (const RenderGraph::RGFrame::RGPassTiming& pass : profiling.Passes)
    {
        if (prepassName == pass.Name && profiling.ResolveStats.Frame >= static_cast<uint64_t>(*settledFrame) &&
            pass.StatisticsState == RenderGraph::RGFrame::RGPassStatisticsState::Measured)
            out.FragmentRuns = pass.Statistics.FragmentShaderInvocations;
    }

    headEmit.Reset();
    rs.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(cacheRoot, ec);
}

// The position of the first depth draw of `material` in `issued`.
size_t IssuePosition(std::span<const uint32_t> issued, uint32_t material)
{
    return static_cast<size_t>(std::find(issued.begin(), issued.end(), material) - issued.begin());
}

// Three Mask cards, registered back to front, and the opaque wall in front of them, registered last.
constexpr std::array<OrderLayer, 4> kCardsBehindTheWall{{
    {"CardFar", MaterialAlphaMode::Mask, -0.8f, 0.8f, 0.25f},
    {"CardMiddle", MaterialAlphaMode::Mask, -0.8f, 0.8f, 0.35f},
    {"CardNear", MaterialAlphaMode::Mask, -0.8f, 0.8f, 0.45f},
    {"Wall", MaterialAlphaMode::Opaque, -1.0f, 1.0f, 0.75f},
}};

// The same cards, and in front of them a wall that a forward producer draws in the camera prepass.
constexpr std::array<OrderLayer, 4> kCardsBehindTheTerrainHead{{
    kCardsBehindTheWall[0],
    kCardsBehindTheWall[1],
    kCardsBehindTheWall[2],
    {"TerrainHead", MaterialAlphaMode::Opaque, -1.0f, 1.0f, 0.75f, /*CutLeftHalf=*/false, /*PrepassHead=*/true},
}};

// The prepass's fragment runs of the cards behind a Mask wall that draws first, and behind the same wall when it
// draws last. Mask keys record in material order, so the wall's place in the scene is its place in the prepass.
struct EarlyRejectionControl
{
    std::optional<uint64_t> WallFirst;
    std::optional<uint64_t> WallLast;
};

// The control of the fragment tests. The two scenes run the same fragments unless the device rejects
// fragments of a discarding head early, which a fragment test needs to show the order.
void MeasureEarlyRejectionControl(IDevice* device, EarlyRejectionControl& out)
{
    constexpr OrderLayer kMaskWall{"MaskWall", MaterialAlphaMode::Mask, -1.0f, 1.0f, 0.75f};
    const std::array<OrderLayer, 4> wallFirst{
        {kMaskWall, kCardsBehindTheWall[0], kCardsBehindTheWall[1], kCardsBehindTheWall[2]}};
    const std::array<OrderLayer, 4> wallLast{
        {kCardsBehindTheWall[0], kCardsBehindTheWall[1], kCardsBehindTheWall[2], kMaskWall}};
    OrderSceneResult first;
    ASSERT_NO_FATAL_FAILURE(DrawOrderScene(device, wallFirst, first));
    OrderSceneResult last;
    ASSERT_NO_FATAL_FAILURE(DrawOrderScene(device, wallLast, last));
    ASSERT_LT(IssuePosition(first.IssuedMaterials, first.LayerMaterials[0]),
              IssuePosition(first.IssuedMaterials, first.LayerMaterials[1]))
        << "the Mask wall that registers first must draw first";
    out.WallFirst = first.FragmentRuns;
    out.WallLast = last.FragmentRuns;
}

// Draws the cards of `layers` alone, then all of `layers` (the cards, and the occluder in front of them last),
// then the control. Expects the cards behind the occluder to run fewer prepass fragments than the cards alone.
// Skips where the control shows that the device rejects no fragment of a discarding head early.
void ExpectFewerCardFragmentsBehindTheOccluder(IDevice* device, std::span<const OrderLayer> layers,
                                               OrderSceneResult& behind)
{
    OrderSceneResult cardsAlone;
    ASSERT_NO_FATAL_FAILURE(DrawOrderScene(device, layers.first(layers.size() - 1), cardsAlone));
    ASSERT_NO_FATAL_FAILURE(DrawOrderScene(device, layers, behind));
    EarlyRejectionControl control;
    ASSERT_NO_FATAL_FAILURE(MeasureEarlyRejectionControl(device, control));
    if (!cardsAlone.FragmentRuns || !behind.FragmentRuns || !control.WallFirst || !control.WallLast)
        GTEST_SKIP() << "the device measured no pipeline statistics for the prepass";
    ::testing::Test::RecordProperty("cardsAloneFragments", std::to_string(*cardsAlone.FragmentRuns));
    ::testing::Test::RecordProperty("behindTheOccluderFragments", std::to_string(*behind.FragmentRuns));
    ::testing::Test::RecordProperty("controlWallFirstFragments", std::to_string(*control.WallFirst));
    ::testing::Test::RecordProperty("controlWallLastFragments", std::to_string(*control.WallLast));
    if (*control.WallFirst >= *control.WallLast)
        GTEST_SKIP() << "the device rejects no fragment of a discarding head early (" << *control.WallFirst
                     << " fragments with the Mask wall first, " << *control.WallLast
                     << " with it last), so the prepass order does not change the count";

    EXPECT_GT(*cardsAlone.FragmentRuns, 0u) << "the cards alone must run fragments";
    EXPECT_LT(*behind.FragmentRuns, *cardsAlone.FragmentRuns)
        << "every card fragment behind " << layers.back().Name
        << " ran its alpha test: the prepass drew the cards before it";
}

} // namespace

// Two meshes of one vertex layout under one material are two batch keys over one
// mesh-pool group range. The prepass draws that range once: a second draw of the
// range draws every instance in it again.
TEST(MaskVertexAlphaDepth, ThePrepassDrawsARangeThatTwoBatchKeysShareOnce)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    size_t issuedDepthDraws = 0;
    HalvesIndirectSlots slots;
    ASSERT_NO_FATAL_FAILURE(DrawTwoFloorHalvesUnderOneMaterial(device.get(), issuedDepthDraws, slots));
    EXPECT_EQ(issuedDepthDraws, 1u) << "the two halves share one range, which the prepass must draw once";
    device->Shutdown();
}

// The prepass that draws the two halves reserves one command slot for each live instance of its
// batches: two halves, two slots, in one draw or two. The frame's sums are its passes' sums, and
// a frame that records no pass reads zero.
TEST(MaskVertexAlphaDepth, ThePrepassReportsTheCommandSlotsItsIndirectDrawsReserve)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    size_t issuedDepthDraws = 0;
    HalvesIndirectSlots slots;
    ASSERT_NO_FATAL_FAILURE(DrawTwoFloorHalvesUnderOneMaterial(device.get(), issuedDepthDraws, slots));
    device->Shutdown();

    const IndirectSlotStats::Frame& drawn = slots.drawnFrame;
    ASSERT_EQ(drawn.passes.size(), 1u) << "the frame recorded one pass with indirect-count draws: the prepass";
    const IndirectSlotStats::Pass& prepass = drawn.passes[0];
    EXPECT_STREQ(prepass.pass, "depth-prepass");
    EXPECT_EQ(prepass.viewId, slots.viewId);
    EXPECT_EQ(prepass.cascadeIndex, GPUDrawStreamBuilder::kCascadeIndexNone);
    EXPECT_EQ(prepass.phase, static_cast<uint8_t>(GPUDrawStreamBuilder::SlicePhase::A));
    EXPECT_EQ(prepass.draws, static_cast<uint32_t>(issuedDepthDraws));
    EXPECT_EQ(prepass.reservedSlots, 2u) << "one slot for each of the two live instances";
    EXPECT_EQ(drawn.draws, prepass.draws);
    EXPECT_EQ(drawn.reservedSlots, prepass.reservedSlots);

    EXPECT_TRUE(slots.emptyFrame.passes.empty());
    EXPECT_EQ(slots.emptyFrame.draws, 0u);
    EXPECT_EQ(slots.emptyFrame.reservedSlots, 0u);
}

// Each pass with indirect-count draws adds its own row under its name and slice key: a cascade pass
// under the cascade's name and index. The frame's sums are the rows' sums, and a pass that issued
// no such draw adds no row.
TEST(MaskVertexAlphaDepth, EachPassReportsItsOwnCommandSlotsAndTheFrameSumsThem)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        GPUDrawStreamBuilder* builder = rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        constexpr uint32_t kViewId       = 3u;
        constexpr uint8_t  kCascadeIndex = 2u;
        constexpr uint8_t  kPhaseA       = static_cast<uint8_t>(GPUDrawStreamBuilder::SlicePhase::A);
        IndirectSlotStats* stats         = &builder->IndirectSlots();
        stats->StartCounting();
        rs.BeginWorldDrawFrame();
        {
            IndirectSlotStats::Tally prepass(stats, DepthPassTag(DepthPassType::Prepass), kViewId,
                                             GPUDrawStreamBuilder::kCascadeIndexNone, kPhaseA);
            prepass.Add(5u);
            prepass.Add(7u);
        }
        {
            IndirectSlotStats::Tally cascade(stats, DepthPassTag(DepthPassType::ShadowCascade), kViewId,
                                             kCascadeIndex, kPhaseA);
            cascade.Add(11u);
        }
        {
            IndirectSlotStats::Tally idle(stats, "color", kViewId, GPUDrawStreamBuilder::kCascadeIndexNone, kPhaseA);
        }
        rs.BeginWorldDrawFrame();
        const IndirectSlotStats::Frame frame = builder->IndirectSlots().Read();

        ASSERT_EQ(frame.passes.size(), 2u) << "the pass with no indirect-count draw adds no row";
        const IndirectSlotStats::Pass& prepass = frame.passes[0];
        EXPECT_STREQ(prepass.pass, "depth-prepass");
        EXPECT_EQ(prepass.cascadeIndex, GPUDrawStreamBuilder::kCascadeIndexNone);
        EXPECT_EQ(prepass.draws, 2u);
        EXPECT_EQ(prepass.reservedSlots, 12u);
        const IndirectSlotStats::Pass& cascade = frame.passes[1];
        EXPECT_STREQ(cascade.pass, "depth-cascade");
        EXPECT_EQ(cascade.viewId, kViewId);
        EXPECT_EQ(cascade.cascadeIndex, kCascadeIndex);
        EXPECT_EQ(cascade.draws, 1u);
        EXPECT_EQ(cascade.reservedSlots, 11u);
        EXPECT_EQ(frame.draws, 3u);
        EXPECT_EQ(frame.reservedSlots, 23u);

        // Two frames that record no pass read zero: the second reuses the storage of the frame above.
        rs.BeginWorldDrawFrame();
        rs.BeginWorldDrawFrame();
        EXPECT_EQ(builder->IndirectSlots().Read().reservedSlots, 0u);
        EXPECT_EQ(builder->IndirectSlots().Read().draws, 0u);
    }
    device->Shutdown();
}

// The tally is off until a reader asks: a pass then adds no row and takes no lock. It starts at the
// frame end after StartCounting, so every pass of one frame sees the same state.
TEST(MaskVertexAlphaDepth, TheTallyCountsOnlyAfterAReaderAsks)
{
    constexpr uint8_t kPhaseA = static_cast<uint8_t>(GPUDrawStreamBuilder::SlicePhase::A);
    IndirectSlotStats stats;
    stats.EndFrame();
    {
        IndirectSlotStats::Tally unasked(&stats, "color", 1u, GPUDrawStreamBuilder::kCascadeIndexNone, kPhaseA);
        unasked.Add(4u);
    }
    stats.EndFrame();
    EXPECT_FALSE(stats.IsCounting());
    EXPECT_TRUE(stats.Read().passes.empty()) << "no reader asked, so the pass added no row";

    stats.StartCounting();
    {
        IndirectSlotStats::Tally beforeFrameEnd(&stats, "color", 1u, GPUDrawStreamBuilder::kCascadeIndexNone, kPhaseA);
        beforeFrameEnd.Add(4u);
    }
    stats.EndFrame();
    EXPECT_TRUE(stats.IsCounting());
    EXPECT_TRUE(stats.Read().passes.empty()) << "the tally starts at the frame end after the ask";

    {
        IndirectSlotStats::Tally counted(&stats, "color", 1u, GPUDrawStreamBuilder::kCascadeIndexNone, kPhaseA);
        counted.Add(4u);
    }
    stats.EndFrame();
    const IndirectSlotStats::Frame frame = stats.Read();
    ASSERT_EQ(frame.passes.size(), 1u);
    EXPECT_EQ(frame.draws, 1u);
    EXPECT_EQ(frame.reservedSlots, 4u);
}

// The card's left half is cut away by its vertex alpha, so the prepass depth
// there must be the floor's: the colour pass discards those fragments, and a
// prepass that kept them would hide the floor behind a surface that never draws.
TEST(MaskVertexAlphaDepth, ThePrepassLeavesTheVertexAlphaCutOutToTheSurfaceBehind)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    const MaterialDocument cardDocument = StandardDocument("VertexAlphaMask", MaterialAlphaMode::Mask);
    float cutOutDepth = -1.0f;
    ASSERT_NO_FATAL_FAILURE(DrawTheCardOverTheFloor(device.get(), cardDocument, cutOutDepth));
    EXPECT_NEAR(cutOutDepth, kFloorDepth, kDepthTolerance)
        << "the depth where vertex alpha cuts the card away must be the floor's: the colour pass discards "
           "those fragments, so a prepass that writes the card's depth there leaves a hole";
    device->Shutdown();
}

// A Mask material that ignores vertex colour is not cut by the vertex alpha in
// its colour pass, so its prepass must keep the card's depth there too: a
// prepass that read the stream anyway would discard what the colour pass draws.
// Its base colour alpha of 0.9 passes the 0.5 cutoff everywhere and keeps it
// masked: DemoteMaskWithoutAlphaSource turns a Mask that ignores vertex colour
// into Opaque only when its base alpha is at least 0.999.
TEST(MaskVertexAlphaDepth, AMaskThatIgnoresVertexColourKeepsItsDepthWhereTheVertexAlphaIsZero)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    MaterialDocument cardDocument = StandardDocument("VertexColourIgnoringMask", MaterialAlphaMode::Mask);
    cardDocument.ignoreVertexColor = true;
    cardDocument.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 0.9f};
    float cutOutDepth = -1.0f;
    ASSERT_NO_FATAL_FAILURE(DrawTheCardOverTheFloor(device.get(), cardDocument, cutOutDepth));
    EXPECT_NEAR(cutOutDepth, kCardDepth, kDepthTolerance)
        << "a material that ignores vertex colour draws its whole card in the colour pass, so the prepass must "
           "write the card's depth where the vertex alpha is 0";
    device->Shutdown();
}

// Which depth draws read the vertex colour: a Mask material's coverage fragment
// in every depth pass that evaluates its opacity, and nothing else, so an opaque
// material's depth and shadow draws keep the position-only layout. A material
// that ignores vertex colour opts out through its colour pass's layout, which
// has no Color stream (AMaskThatIgnoresVertexColourKeepsItsDepthWhereTheVertexAlphaIsZero).
TEST(MaskVertexAlphaDepth, OnlyAMaskedCoverageFragmentReadsTheVertexColour)
{
    constexpr DepthPassType kCoveragePasses[] = {
        DepthPassType::Prepass,     DepthPassType::ShadowCascade, DepthPassType::AreaShadow,
        DepthPassType::SpotShadow,  DepthPassType::PointShadow,   DepthPassType::DeformationMotion};
    for (const DepthPassType pass : kCoveragePasses)
    {
        EXPECT_TRUE(DepthPassReadsVertexColor(pass, MaterialAlphaMode::Mask))
            << "pass " << static_cast<int>(pass) << ": the coverage fragment must see the vertex alpha";
        EXPECT_FALSE(DepthPassReadsVertexColor(pass, MaterialAlphaMode::Opaque))
            << "pass " << static_cast<int>(pass) << ": an opaque draw keeps the position-only layout";
    }
    EXPECT_FALSE(DepthPassReadsVertexColor(DepthPassType::TransmittanceCascade, MaterialAlphaMode::Mask))
        << "the glass tint writes the transmission colour without evaluating opacity";
}

// The camera prepass draws its occluders first: the opaque wall's draw comes before the draw of each
// Mask card behind it, though the cards' material indices sort first.
TEST(MaskVertexAlphaDepth, ThePrepassDrawsTheWallBeforeTheCardsBehindIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    OrderSceneResult scene;
    ASSERT_NO_FATAL_FAILURE(DrawOrderScene(device.get(), kCardsBehindTheWall, scene));
    device->Shutdown();

    const size_t wall = IssuePosition(scene.IssuedMaterials, scene.LayerMaterials.back());
    for (size_t layer = 0; layer + 1 < kCardsBehindTheWall.size(); ++layer)
        EXPECT_LT(wall, IssuePosition(scene.IssuedMaterials, scene.LayerMaterials[layer]))
            << kCardsBehindTheWall[layer].Name << " draws before the wall, so the early depth test cannot reject it";
}

// The recover pass records its keys in the prepass's order: the opaque wall before each Mask card behind it, so
// the early depth test rejects the fragments of a recovered card behind a recovered wall.
TEST(MaskVertexAlphaDepth, TheRecoverPassRecordsTheWallBeforeTheCardsBehindIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    OrderSceneResult scene;
    ASSERT_NO_FATAL_FAILURE(DrawOrderScene(device.get(), kCardsBehindTheWall, scene));
    device->Shutdown();

    ASSERT_TRUE(EveryLayerIssued(scene.LayerMaterials, scene.RecoverMaterials))
        << "the recover pass did not record every key";
    const size_t wall = IssuePosition(scene.RecoverMaterials, scene.LayerMaterials.back());
    for (size_t layer = 0; layer + 1 < kCardsBehindTheWall.size(); ++layer)
        EXPECT_LT(wall, IssuePosition(scene.RecoverMaterials, scene.LayerMaterials[layer]))
            << "the recover pass records " << kCardsBehindTheWall[layer].Name << " before the wall";
}

// The order changes only the work: the depth target is bit-equal when the wall draws first (opaque)
// and when it draws after the cards (a Mask wall with no cut, which the prepass orders by material).
TEST(MaskVertexAlphaDepth, TheDepthIsTheSameWhetherTheWallDrawsFirstOrLast)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    // A cut card in front of the wall, the wall over the right part of the target, a card behind both.
    std::array<OrderLayer, 3> layers{{
        {"CutCardInFront", MaterialAlphaMode::Mask, -0.8f, 0.8f, 0.75f, /*CutLeftHalf=*/true},
        {"CardBehind", MaterialAlphaMode::Mask, -1.0f, 1.0f, 0.25f},
        {"Wall", MaterialAlphaMode::Opaque, -0.4f, 1.0f, 0.5f},
    }};
    OrderSceneResult wallFirst;
    ASSERT_NO_FATAL_FAILURE(DrawOrderScene(device.get(), layers, wallFirst));
    layers[2].AlphaMode = MaterialAlphaMode::Mask;
    OrderSceneResult wallLast;
    ASSERT_NO_FATAL_FAILURE(DrawOrderScene(device.get(), layers, wallLast));
    device->Shutdown();

    EXPECT_LT(IssuePosition(wallFirst.IssuedMaterials, wallFirst.LayerMaterials[2]),
              IssuePosition(wallFirst.IssuedMaterials, wallFirst.LayerMaterials[0]))
        << "the opaque wall draws before the cards";
    EXPECT_GT(IssuePosition(wallLast.IssuedMaterials, wallLast.LayerMaterials[2]),
              IssuePosition(wallLast.IssuedMaterials, wallLast.LayerMaterials[1]))
        << "the Mask wall draws after the cards";
    // The run's XML records the depth's hash, so two builds can compare their depth.
    ::testing::Test::RecordProperty("wallFirstDepthFnv1a",
                                    std::to_string(Hashing::Fnv1a64(wallFirst.Depth.data(), wallFirst.Depth.size())));
    ASSERT_EQ(wallFirst.Depth.size(), static_cast<size_t>(kOrderTargetSize) * kOrderTargetSize * sizeof(float));
    EXPECT_TRUE(wallFirst.Depth == wallLast.Depth) << "the order of the prepass's draws changed its depth";
}

// Three Mask cards behind an opaque wall run fewer prepass fragments than the cards alone: the wall's depth
// is there first, and the early depth test rejects card fragments before their alpha test. The test GPU
// rejects them only coarsely, so the count stays above zero (kOrderTargetSize).
TEST(MaskVertexAlphaDepth, TheCardsBehindAWallRunFewerFragmentsInThePrepass)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    OrderSceneResult behindTheWall;
    ASSERT_NO_FATAL_FAILURE(
        ExpectFewerCardFragmentsBehindTheOccluder(device.get(), kCardsBehindTheWall, behindTheWall));
    device->Shutdown();
}

// The camera prepass draws a forward producer's head, as the terrain's, before the Mask cards behind it: the
// cards run fewer prepass fragments than the cards alone.
TEST(MaskVertexAlphaDepth, TheCardsBehindATerrainHeadRunFewerFragmentsInThePrepass)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No graphics device available";
    OrderSceneResult behindTheHead;
    ASSERT_NO_FATAL_FAILURE(
        ExpectFewerCardFragmentsBehindTheOccluder(device.get(), kCardsBehindTheTerrainHead, behindTheHead));
    device->Shutdown();
    // Only the head covers the left edge of the target.
    EXPECT_NEAR(DepthAt(behindTheHead.Depth, kOrderTargetSize, 2u, kOrderTargetSize / 2u),
                kCardsBehindTheTerrainHead.back().Depth, kDepthTolerance)
        << "the prepass did not draw the terrain head";
}
