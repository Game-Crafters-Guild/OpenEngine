// The colour pass reads the camera prepass depth through the reverse-Z
// GreaterOrEqual test, so both must give the same depth at every pixel, or the
// colour pass drops the pixels the prepass wrote nearer than it. A material whose
// modifier has a zero envelope still runs the modifier in its colour pass. Under
// fast math, a program without the modifier can round the same position code
// differently, so the prepass draws such a material on its own program.
//
// The rendered tests draw a placed, tessellated trunk through the engine's world
// path twice: with the depth prepass (the world pass only reads its depth) and
// without one (the depth is the colour program's). The two depths must be equal
// bit for bit, and the colour pass must mark every pixel the prepass covered. A
// plain material is the control: its prepass takes the shared program.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/HotReloadIntegration.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"

#include "HeldPipelineBuilds.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestGraphicsInterfaces.h"

#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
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

constexpr uint32_t kTargetSize = 128u;
constexpr uint64_t kWorldId = 12u;
constexpr uint32_t kCentre = kTargetSize / 2u;
// The trunk covers most of the target.
constexpr uint32_t kMinTrunkPixels = 6000u;
// The masked trunk's cutoff keeps about half of it.
constexpr uint32_t kMinMaskedTrunkPixels = 2000u;
// The colour and the depth programs compile on the first frames that draw them
// and publish at a later frame begin.
constexpr int kMaxFrames = 12;
// The trunk's instance: a turn about y, a scale and a translation, as a placed tree has.
constexpr float kTrunkYaw = 0.6f;
constexpr float kTrunkScale = 1.7f;
const Mathematics::Vector3 kTrunkOrigin(23.4f, 1.3f, 37.9f);

// A tree sway vertex modifier written for this test. It reads the instance origin
// before its early return, and its envelope resolves to 0 m at treeWindScale 0.
// The bark material sets TREE_BARK, which removes the flutter along the normal.
constexpr std::string_view kTreeWindModifier = R"glsl(// Sways the mesh along a local direction.
// A modifier's declarations replace the legacy lanes of a surface that declares none.
// The standard surface reads its base color from lane 0, so the fixture declares it first.
// @property vec4 baseColor "Base Color" default=1,1,1,1
// @property bool treeWindEnabled "Animate Tree" default=false
// @property float treeWindScale "Wind Amount" default=0 range=0,0.25
// @property vec3 treeSwayDirection "Local Sway Direction" default=1,0,0
// @deformationEnvelope 0.5 scaledBy=treeWindScale

// The adapter includes this guarded file before the modifier; the include here
// keeps the fixture on the same sector contract by itself.
#include "Includes/camera_relative.glsl"

vec3 ModifyVertex(vec3 position, inout InstanceData inst)
{
    // Under fast math, this read can change the order in which the model transform is summed.
    vec3 origin = inst.modelMatrix[3].xyz + vec3(inst.sector) * GE_SECTOR_SIZE;
    inst.custom0.x = origin.y;
    // At treeWindScale 0 the declared envelope is 0 m, so the engine can draw depth
    // without this modifier: return the exact position then, also when enabled.
    if (!Props.treeWindEnabled || Props.treeWindScale <= 0.0)
        return position;

    float sway = sin(inst.deformationTimeSeconds) * clamp(Props.treeWindScale, 0.0, 0.25);
    vec3 result = position + Props.treeSwayDirection * sway;
#if !defined(GE_USER_TREE_BARK) && defined(HAS_NORMAL)
    result += aNormal * (0.1 * sway);
#endif
    return result;
}
)glsl";

// The bark's two wind states with a zero envelope: off, and on at amount 0.
enum class TrunkMaterial
{
    Plain,
    BarkWindOff,
    BarkWindOnAtZero,
};

// The trunk's local point `p` in world space: scale, then the turn about y, then the origin.
Mathematics::Vector3 TrunkToWorld(const Mathematics::Vector3& p)
{
    const float c = std::cos(kTrunkYaw);
    const float s = std::sin(kTrunkYaw);
    const Mathematics::Vector3 q(p.x * kTrunkScale, p.y * kTrunkScale, p.z * kTrunkScale);
    return Mathematics::Vector3(kTrunkOrigin.x + c * q.x + s * q.z, kTrunkOrigin.y + q.y,
                                kTrunkOrigin.z - s * q.x + c * q.z);
}

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 65536) {}
};

// The shader profile is process state that a device's Initialize can set; the
// other cases in this process must compile with the profile they started with.
struct RestoredShaderCompileProfile
{
    RestoredShaderCompileProfile()
        : Compat(IsCompatShaderProfile()), InterpolationFunctions(AreInterpolationFunctionsAvailable())
    {
    }
    ~RestoredShaderCompileProfile()
    {
        SetCompatShaderProfile(Compat);
        SetInterpolationFunctionsAvailable(InterpolationFunctions);
    }
    RestoredShaderCompileProfile(const RestoredShaderCompileProfile&) = delete;
    RestoredShaderCompileProfile& operator=(const RestoredShaderCompileProfile&) = delete;
    bool Compat;
    bool InterpolationFunctions;
};

std::unique_ptr<IDevice> CreateDevice(GraphicsAPI api, std::string& skipReason)
{
    DeviceDesc desc{};
    desc.preferredAPI = api;
    desc.enableSwapchain = false;
    return TestUtils::CreateTestDeviceOfInterface(desc, skipReason);
}

TextureDesc TargetDesc(TextureFormat format, uint32_t usage, uint32_t sampleCount)
{
    TextureDesc desc{};
    desc.width = kTargetSize;
    desc.height = kTargetSize;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = sampleCount;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = usage;
    return desc;
}

// The front half of a tapered trunk, 25 by 25 vertices, facing local -z. It has
// normals, tangents and a red colour mask, as a bark mesh can have. With
// `cutPattern`, the colour's alpha is a checker of 4 by 4 vertex blocks of 0 and 1
// (the target's centre in a block of 1), which a Mask cutoff of 0.5 cuts.
Mesh MakeTrunkMesh(bool cutPattern)
{
    constexpr uint32_t kSteps = 24u;
    constexpr float kHalfAngle = 1.3f;
    constexpr float kHalfHeight = 0.8f;
    Mesh mesh{};
    mesh.Name = "Trunk";
    for (uint32_t row = 0; row <= kSteps; ++row)
    {
        const float y = kHalfHeight * (2.0f * static_cast<float>(row) / kSteps - 1.0f);
        const float radius = 0.45f - 0.08f * y;
        for (uint32_t column = 0; column <= kSteps; ++column)
        {
            const float angle = kHalfAngle * (2.0f * static_cast<float>(column) / kSteps - 1.0f);
            Vertex v{};
            v.Position[0] = radius * std::sin(angle);
            v.Position[1] = y;
            v.Position[2] = -radius * std::cos(angle);
            v.Normal[0] = std::sin(angle);
            v.Normal[2] = -std::cos(angle);
            v.Tangent[0] = std::cos(angle);
            v.Tangent[2] = std::sin(angle);
            v.TexCoords[0] = static_cast<float>(column) / kSteps;
            v.TexCoords[1] = static_cast<float>(row) / kSteps;
            mesh.Vertices.push_back(v);
            const float alpha = cutPattern && ((row + 2u) / 4u + (column + 2u) / 4u) % 2u == 1u ? 0.0f : 1.0f;
            mesh.Color0.insert(mesh.Color0.end(), {1.0f, 0.0f, 0.0f, alpha});
        }
    }
    for (uint32_t row = 0; row < kSteps; ++row)
    {
        for (uint32_t column = 0; column < kSteps; ++column)
        {
            const uint32_t a = row * (kSteps + 1u) + column;
            const uint32_t b = a + kSteps + 1u;
            mesh.Indices.insert(mesh.Indices.end(), {a, b, a + 1u, a + 1u, b, b + 1u});
        }
    }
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
    return mesh;
}

MaterialDocument OpaqueDocument(const char* name)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = MaterialAlphaMode::Opaque;
    doc.doubleSided = true;
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};
    return doc;
}

// A Mask material whose coverage is the mesh's vertex alpha against a cutoff of 0.5.
MaterialDocument MaskDocument(const char* name)
{
    MaterialDocument doc = OpaqueDocument(name);
    doc.alphaMode = MaterialAlphaMode::Mask;
    doc.properties["alphaCutoff"] = 0.5f;
    return doc;
}

uint32_t AddInstance(RenderServices& rs, const MeshGPUEntry& entry, const Material& material)
{
    const float c = std::cos(kTrunkYaw);
    const float s = std::sin(kTrunkYaw);
    const Matrix4x4 model = Mathematics::MakeTranslation(kTrunkOrigin) * Mathematics::MakeRotationY(kTrunkYaw) *
                            Mathematics::MakeScale(Mathematics::Vector3(kTrunkScale, kTrunkScale, kTrunkScale));
    GPUInstance instance{};
    instance.transform = model;
    instance.prevTransform = model;
    instance.normalMatrixCol0 = Vector3(c / kTrunkScale, 0.0f, -s / kTrunkScale);
    instance.normalMatrixCol1 = Vector4(0.0f, 1.0f / kTrunkScale, 0.0f, 0.0f);
    instance.normalMatrixCol2 = Vector4(s / kTrunkScale, 0.0f, c / kTrunkScale, 0.0f);
    instance.renderLayerMask = 1u;
    instance.meshIndex = entry.gpuMeshIndex;
    instance.materialIndex = material.GetGpuSceneMaterialIndex();
    instance.flags = DepthClassInstanceFlagBits(
                         rs.Materials().GetMaterialDepthClass(material.GetGpuSceneMaterialIndex())) |
                     (PackWorldKey16(kWorldId) << 16);
    instance.lodBias = 0.0f;
    instance.boundingCenter = kTrunkOrigin;
    instance.boundingRadius = 2.0f * kTrunkScale;
    return rs.GetGPUScene()->AddInstance(instance);
}

struct FrameReadback
{
    std::vector<uint32_t> DepthBits; // the depth target's raw bits per pixel
    std::vector<uint8_t> ColourAlpha; // the colour target's alpha per pixel
};

FrameReadback Unpack(const ViewReadbackResult& depth, const ViewReadbackResult& colour)
{
    FrameReadback out{};
    const size_t pixels = static_cast<size_t>(kTargetSize) * kTargetSize;
    if (depth.pixels.size() == pixels * sizeof(uint32_t))
    {
        out.DepthBits.resize(pixels);
        std::memcpy(out.DepthBits.data(), depth.pixels.data(), depth.pixels.size());
    }
    if (colour.pixels.size() == pixels * 4u)
    {
        out.ColourAlpha.resize(pixels);
        for (size_t i = 0; i < pixels; ++i)
            out.ColourAlpha[i] = colour.pixels[i * 4u + 3u];
    }
    return out;
}

float DepthAt(const FrameReadback& frame, uint32_t x, uint32_t y)
{
    float depth = 0.0f;
    if (!frame.DepthBits.empty())
        std::memcpy(&depth, &frame.DepthBits[static_cast<size_t>(y) * kTargetSize + x], sizeof(float));
    return depth;
}

// The comparison over one settled pair of frames.
struct PairCounts
{
    uint32_t Covered = 0;          // pixels either frame wrote a depth to
    uint32_t DifferingDepth = 0;   // pixels whose depth bits differ between the frames
    uint32_t Dropped = 0;          // prepass-covered pixels the colour pass did not draw
    uint32_t ColourOnlyUnmarked = 0; // colour-only pixels with a depth but no colour
    uint32_t HeldPrepassDepth = 0;   // pixels the prepass wrote while its head's pipeline was held
    uint32_t MissingWhileHeld = 0;   // colour-only pixels a frame drew no colour to while the head was held
    bool CountedOnEqual = false;     // a Mask pair: its Equal pipeline was built before the counted frame drew
    bool PrepassHeadBuiltFor4x = false; // 4x frames: the prepass head's pipeline is built for the 4x formats
    bool PrepassHeadBuiltFor1x = false; // 4x frames: something asked for the head at one sample
    bool PrepassHeadBuilt = false;      // the prepass head's pipeline is built for one sample
    bool AskedHeadWithoutInstanced = false; // a prepass head without Instanced was asked for and published
    Rendering::IndirectSlotStats::Frame ColorOnlySlots; // the counted color-only frame's tally
};

// What DrawThePair draws: the pair it compares, the prepass head held, 4x frames only, or prepass frames
// under a world pass declared without Instanced.
enum class PairMode : uint8_t
{
    Compare,
    HoldPrepassHead,
    Multisampled,
    WorldPassWithoutInstanced,
};

// Whether `pipeline` tests depth Equal and is built for `formats`, so a draw that asks for it draws with it.
bool TestsEqualAndIsBuilt(const IDevice& device, GraphicsPipelineId pipeline, const PipelineFormatKey& formats)
{
    const GraphicsPipelineDesc* desc = device.LookupGraphicsPipeline(pipeline);
    return desc && desc->DepthStencil.depthCompareOp == CompareOp::Equal &&
           device.TryGetWarmGraphicsPipeline(pipeline, formats).IsValid();
}

class ZeroEnvelopeDepth : public ::testing::TestWithParam<GraphicsAPI>
{
  protected:
    // Draws the card with the material `doc` describes in a frame with the prepass
    // and a frame without, until both frames drew it, and compares them.
    // With PairMode::HoldPrepassHead, draws the colour-only frame until it settles, builds the colour pass's
    // Equal pipeline, then holds every pipeline build and draws frames with the prepass: the prepass cannot draw
    // the card's head, and the colour pass must still draw every pixel the colour-only frame drew.
    // With PairMode::Multisampled, draws 4x frames with the prepass and reads which pipelines they built.
    void DrawThePair(IDevice* device, MaterialDocument doc, TrunkMaterial trunk, PairMode mode, PairCounts& counts,
                     uint32_t trunkCount = 1u)
    {
        const uint32_t samples = mode == PairMode::Multisampled ? 4u : 1u;
        const bool hasModifier = trunk != TrunkMaterial::Plain;
        const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() / ("ge_zero_envelope_depth_" + GUID::Generate().ToString());
        std::filesystem::create_directories(root / "Modifiers");
        if (hasModifier)
        {
            {
                std::ofstream out(root / "Modifiers" / "tree_wind.glsl", std::ios::binary | std::ios::trunc);
                out << kTreeWindModifier;
            }
            NotifyShaderSourcesChanged();
            doc.vertexModifier = "tree_wind.glsl";
            doc.keywords = {"TREE_BARK"};
            doc.properties["treeWindScale"] = 0.0f;
            doc.properties["treeWindEnabled"] = trunk == TrunkMaterial::BarkWindOnAtZero;
        }

        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device));
        ASSERT_NE(rs.GetGPUScene(), nullptr);
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = root / "Shaders";
        context.IncludeDirs = {shaderDir};
        context.ProjectRoots = {root / "Modifiers"};
        rs.Materials().SetMaterialBuildContext(context);

        Material* card = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
        ASSERT_NE(card, nullptr);
        const uint32_t materialIndex = card->GetGpuSceneMaterialIndex();
        ASSERT_EQ(HasKeyword(card->GetVariantKey().materialKeywords, MaterialKeyword::HasVertexMod), hasModifier);
        const MaterialDepthClass depthClass = rs.Materials().GetMaterialDepthClass(materialIndex);
        const bool masked = doc.alphaMode == MaterialAlphaMode::Mask;
        if (!masked)
        {
            ASSERT_NE(depthClass, MaterialDepthClass::MaterialDependent)
                << "a zero-envelope or plain material must be in a shared depth class";
        }

        const Mesh mesh = MakeTrunkMesh(masked);
        const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
        const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(handle);
        ASSERT_NE(entry, nullptr);

        const CameraId cameraId = rs.Views().AllocateCamera("ZeroEnvelopeDepth.Camera");
        // An off-axis camera about 2.9 m in front of the trunk, so every product in
        // the clip chain has operands that a reordered evaluation rounds differently.
        const Mathematics::Vector3 eye = TrunkToWorld(Mathematics::Vector3(0.2f, 0.25f, -1.7f));
        const Mathematics::Matrix4x4 view = Mathematics::MakeLookAtLH(
            eye, TrunkToWorld(Mathematics::Vector3(0.0f, 0.0f, -0.3f)), Mathematics::Vector3(0.0f, 1.0f, 0.0f));
        const Mathematics::Matrix4x4 proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0471976f, 1.0f, 0.1f, 100.0f);
        CameraData camera{};
        camera.view = view;
        camera.proj = proj;
        camera.viewProj = proj * view;
        camera.viewRel = view;
        camera.viewProjRel = camera.viewProj;
        camera.cameraPos = Mathematics::Vector4(eye.x, eye.y, eye.z, 0.0f);
        rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 100.0f});
        const ViewId viewId = rs.Views().AllocateView("ZeroEnvelopeDepth.View", cameraId);
        rs.Views().SetViewRenderLayerMask(viewId, GameEngine::Rendering::RenderLayerMask::Default());
        rs.Views().SetViewWorldId(viewId, kWorldId);
        // Alpha 0 marks a pixel the colour pass did not draw: the opaque card writes alpha 1.
        ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearColorValue.a = 0.0f;
        clear.clearDepth = true;
        clear.clearDepthValue = 0.0f;
        rs.Views().SetViewTargets(viewId, 0, 0, 0, clear);

        // Every trunk is one instance of the same batch, at the same place.
        std::vector<WorldSubmissionRecord> submissions;
        for (uint32_t trunkIndex = 0; trunkIndex < trunkCount; ++trunkIndex)
        {
            submissions.push_back(WorldSubmissionRecord{
                viewId, handle, card, AddInstance(rs, *entry, *card), RenderLayerMask::Default(), 0u});
        }
        rs.GetDrawStreamBuilder()->IndirectSlots().StartCounting();

        const MaterialKeyword worldPassKeywords =
            mode == PairMode::WorldPassWithoutInstanced ? MaterialKeyword::None : MaterialKeyword::Instanced;
        FramePools pools(device);
        RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        auto drawFrame = [&](bool withPrepass, FrameReadback& out) {
            frame.BeginFrame(frameIndex);
            rs.BeginWorldDrawFrame();
            rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
            ++frameIndex;
            rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
            rs.BuildWorldBatchKeys();
            rs.Materials().FinalizeFrameBuffers();
            if (rs.GetGPUScene()->IsDirty())
                rs.GetGPUScene()->FlushGPUBuffers();

            const uint32_t readable = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferSrc);
            const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
                withPrepass ? "ZeroEnvelopeDepth.PrepassDepth" : "ZeroEnvelopeDepth.ColourDepth",
                TargetDesc(TextureFormat::D32_FLOAT, static_cast<uint32_t>(TextureUsage::DepthStencil) | readable, samples));
            const RenderGraph::RGTexture colour = frame.ImportPersistentTexture(
                withPrepass ? "ZeroEnvelopeDepth.PrepassColour" : "ZeroEnvelopeDepth.ColourColour",
                TargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget) | readable, samples));

            rs.ScheduleGpuSkinningAndRetarget(frame);
            rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
            rs.ScheduleWorldBucketerDispatches(frame);
            if (withPrepass)
            {
                ASSERT_TRUE(rs.AddWorldDepthPrepassForView(frame, viewId, depth, 0.0f).IsValid());
            }
            RenderServices::WorldPassTargetsRG targets{};
            targets.Color = colour;
            targets.Depth = depth;
            const auto world = rs.AddWorldPassForView(frame, viewId, targets, worldPassKeywords);
            ASSERT_TRUE(world.Pass.IsValid());
            frame.MarkOutput(world.EffectiveColor);
            frame.MarkOutput(depth);
            if (samples > 1u)
            {
                // A multisampled frame is not read back: its row reads the pipelines the frame built.
                frame.Execute();
                device->WaitForIdle();
                return;
            }

            const auto depthTicket = RequestTextureReadbackRG(device, frame, depth, "ZeroEnvelopeDepth.Depth");
            const auto colourTicket =
                RequestTextureReadbackRG(device, frame, world.EffectiveColor, "ZeroEnvelopeDepth.Colour");
            ASSERT_TRUE(depthTicket);
            ASSERT_TRUE(colourTicket);
            frame.Execute();
            OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
            device->WaitForIdle();

            ViewReadbackResult depthResult{};
            ViewReadbackResult colourResult{};
            ASSERT_TRUE(depthTicket->TryGet(depthResult)) << "the depth readback did not resolve";
            ASSERT_TRUE(colourTicket->TryGet(colourResult)) << "the colour readback did not resolve";
            out = Unpack(depthResult, colourResult);
            ASSERT_FALSE(out.DepthBits.empty()) << "depth readback size " << depthResult.pixels.size();
            ASSERT_FALSE(out.ColourAlpha.empty()) << "colour readback size " << colourResult.pixels.size();
        };

        // A pair counts once the colour-only frame drew the card in depth and colour,
        // and the prepass frame drew its depth and read back the same as the frame
        // before: its colour pass then compiled too, and a hole it leaves is real.
        auto cardDrawn = [](const FrameReadback& f, bool needsColour) {
            const float centre = DepthAt(f, kCentre, kCentre);
            return centre > 0.0f && centre < 1.0f &&
                   (!needsColour || f.ColourAlpha[static_cast<size_t>(kCentre) * kTargetSize + kCentre] != 0u);
        };
        if (mode == PairMode::Multisampled)
        {
            ASSERT_NO_FATAL_FAILURE(DrawMultisampledFrames(*device, rs, *card, *entry, drawFrame, counts));
            rs.Shutdown();
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
            return;
        }
        if (mode == PairMode::WorldPassWithoutInstanced)
        {
            ASSERT_NO_FATAL_FAILURE(DrawUnderAWorldPassWithoutInstanced(*device, rs, *card, *entry, drawFrame, counts));
            rs.Shutdown();
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
            return;
        }
        if (mode == PairMode::HoldPrepassHead)
        {
            ASSERT_NO_FATAL_FAILURE(DrawWithThePrepassHeadHeld(*device, rs, *card, *entry, viewId, drawFrame, counts));
            rs.Shutdown();
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
            return;
        }
        // A Mask pair counts on the Equal pipeline: it is built before the pair, as the held row builds it.
        GraphicsPipelineId equalPipeline{};
        if (masked)
        {
            FrameReadback declaresTheFormats{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(false, declaresTheFormats));
            ASSERT_NO_FATAL_FAILURE(BuildTheEqualPipeline(rs, *card, *entry, viewId, equalPipeline));
        }
        std::optional<FrameReadback> prepassFrame;
        std::optional<FrameReadback> colourFrame;
        std::optional<FrameReadback> lastPrepass;
        for (int attempt = 0; attempt < kMaxFrames && !(prepassFrame && colourFrame); ++attempt)
        {
            FrameReadback colourOnly{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(false, colourOnly));
            const bool equalBuilt = masked && TestsEqualAndIsBuilt(*device, equalPipeline,
                                                                   rs.Views().GetViewWorldColorFormatKey(viewId));
            FrameReadback withPrepass{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(true, withPrepass));
            const bool stable = lastPrepass && lastPrepass->DepthBits == withPrepass.DepthBits &&
                                lastPrepass->ColourAlpha == withPrepass.ColourAlpha;
            if (cardDrawn(colourOnly, true) && cardDrawn(withPrepass, false) && stable)
            {
                // The prepass frame's start ended the color-only frame, so its tally is the reading now.
                counts.ColorOnlySlots = rs.GetDrawStreamBuilder()->IndirectSlots().Read();
                colourFrame = std::move(colourOnly);
                prepassFrame = std::move(withPrepass);
                counts.CountedOnEqual = equalBuilt;
            }
            else
                lastPrepass = std::move(withPrepass);
        }
        ASSERT_TRUE(prepassFrame && colourFrame)
            << "the card did not draw in both frames, or the prepass frame did not settle, in " << kMaxFrames
            << " frame pairs";
        EXPECT_EQ(rs.Materials().GetMaterialDepthClass(materialIndex), depthClass)
            << "the depth class changed while the pair drew; the instance flags carry the first one";

        for (size_t i = 0; i < prepassFrame->DepthBits.size(); ++i)
        {
            const uint32_t a = prepassFrame->DepthBits[i];
            const uint32_t b = colourFrame->DepthBits[i];
            counts.Covered += (a != 0u || b != 0u) ? 1u : 0u;
            counts.DifferingDepth += a != b ? 1u : 0u;
            counts.Dropped += (a != 0u && prepassFrame->ColourAlpha[i] == 0u) ? 1u : 0u;
            counts.ColourOnlyUnmarked += (b != 0u && colourFrame->ColourAlpha[i] == 0u) ? 1u : 0u;
        }
        // In the test's XML: the backend and the counts the verdict reads.
        ::testing::Test::RecordProperty("backend", device->GetAPI() == GraphicsAPI::Metal ? "Metal" : "Vulkan");
        ::testing::Test::RecordProperty("covered", static_cast<int>(counts.Covered));
        ::testing::Test::RecordProperty("differingDepth", static_cast<int>(counts.DifferingDepth));
        ::testing::Test::RecordProperty("dropped", static_cast<int>(counts.Dropped));

        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    template <class DrawFrame>
    void DrawWithThePrepassHeadHeld(IDevice& device, RenderServices& rs, const Material& card, const MeshGPUEntry& entry,
                                    ViewId viewId, DrawFrame& drawFrame, PairCounts& counts)
    {
        FrameReadback colourOnly{};
        for (int attempt = 0; attempt < kMaxFrames; ++attempt)
        {
            ASSERT_NO_FATAL_FAILURE(drawFrame(false, colourOnly));
            if (colourOnly.ColourAlpha[static_cast<size_t>(kCentre) * kTargetSize + kCentre] != 0u)
                break;
        }
        ASSERT_NE(colourOnly.ColourAlpha[static_cast<size_t>(kCentre) * kTargetSize + kCentre], 0u)
            << "the colour-only frame did not draw the card";

        // The pipeline a head that tests the prepass's coverage draws with, built before the hold.
        GraphicsPipelineId equalPipeline{};
        ASSERT_NO_FATAL_FAILURE(BuildTheEqualPipeline(rs, card, entry, viewId, equalPipeline));

        Testing::HeldPipelineBuilds held(device);
        constexpr int kHeldFrames = 3;
        for (int frame = 0; frame < kHeldFrames; ++frame)
        {
            FrameReadback withPrepass{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(true, withPrepass));
            for (size_t i = 0; i < withPrepass.DepthBits.size(); ++i)
            {
                counts.HeldPrepassDepth += withPrepass.DepthBits[i] != 0u ? 1u : 0u;
                counts.MissingWhileHeld += (colourOnly.ColourAlpha[i] != 0u && withPrepass.ColourAlpha[i] == 0u) ? 1u : 0u;
            }
        }
        counts.Covered = 0;
        for (const uint8_t alpha : colourOnly.ColourAlpha)
            counts.Covered += alpha != 0u ? 1u : 0u;
        ::testing::Test::RecordProperty("covered", static_cast<int>(counts.Covered));
        ::testing::Test::RecordProperty("heldPrepassDepth", static_cast<int>(counts.HeldPrepassDepth));
        ::testing::Test::RecordProperty("missingWhileHeld", static_cast<int>(counts.MissingWhileHeld));
        held.RunAll();
    }

    // Draws 4x frames with the prepass until the prepass head's pipeline is built for the 4x formats, then notes
    // whether a pipeline for one sample was built too: only the Equal decision (MaskHeadsTestingPrepassCoverage)
    // asks for the head before the prepass records, and it must ask with the prepass depth's sample count.
    template <class DrawFrame>
    static void DrawMultisampledFrames(IDevice& device, RenderServices& rs, const Material& card,
                                       const MeshGPUEntry& entry, DrawFrame& drawFrame, PairCounts& counts)
    {
        MeshGPUEntryBindings bindings{};
        ASSERT_TRUE(rs.GetMeshGPURegistry().TryGetDrawableBindings(entry, bindings));
        const EntityDepthHead head = ChooseEntityDepthHead(card, entry, bindings, DepthPassType::Prepass,
                                                           MaterialKeyword::Instanced, /*cpuDrawStream=*/false);
        PipelineFormatKey formats4x{};
        formats4x.DepthFormat = TextureFormat::D32_FLOAT;
        formats4x.RasterizationSamples = 4;
        PipelineFormatKey formats1x = formats4x;
        formats1x.RasterizationSamples = 1;
        for (int attempt = 0; attempt < kMaxFrames && !counts.PrepassHeadBuiltFor4x; ++attempt)
        {
            FrameReadback unread{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(true, unread));
            const PipelineVariantCache::VariantServeUnit* unit = rs.Materials().Variants().FindOrRequestPrepassVariant(
                card, head.DrawVertexFlags, entry.topology, head.Choice.Keywords, rs.GetFrontFace());
            if (!unit)
                continue;
            counts.PrepassHeadBuiltFor4x = device.TryGetWarmGraphicsPipeline(unit->PipelineId, formats4x).IsValid();
            counts.PrepassHeadBuiltFor1x = device.TryGetWarmGraphicsPipeline(unit->PipelineId, formats1x).IsValid();
        }
    }

    // Draws prepass frames until the prepass head is built and no compile of the card is in flight, then notes
    // whether a prepass head without Instanced was published. The Equal decision (MaskHeadsTestingPrepassCoverage)
    // must ask for the head the prepass draws, also when the world pass is declared without Instanced.
    template <class DrawFrame>
    static void DrawUnderAWorldPassWithoutInstanced(IDevice& device, RenderServices& rs, const Material& card,
                                                    const MeshGPUEntry& entry, DrawFrame& drawFrame,
                                                    PairCounts& counts)
    {
        MeshGPUEntryBindings bindings{};
        ASSERT_TRUE(rs.GetMeshGPURegistry().TryGetDrawableBindings(entry, bindings));
        const EntityDepthHead drawn = ChooseEntityDepthHead(card, entry, bindings, DepthPassType::Prepass,
                                                            kEntityDepthPassKeywords, /*cpuDrawStream=*/false);
        const EntityDepthHead withoutInstanced = ChooseEntityDepthHead(
            card, entry, bindings, DepthPassType::Prepass, MaterialKeyword::None, /*cpuDrawStream=*/false);
        ASSERT_FALSE(HasKeyword(withoutInstanced.Choice.Keywords, MaterialKeyword::Instanced));
        PipelineFormatKey formats{};
        formats.DepthFormat = TextureFormat::D32_FLOAT;
        formats.RasterizationSamples = 1;
        PipelineVariantCache& variants = rs.Materials().Variants();
        for (int attempt = 0; attempt < kMaxFrames && !counts.PrepassHeadBuilt; ++attempt)
        {
            FrameReadback unread{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(true, unread));
            const PipelineVariantCache::VariantServeUnit* unit = variants.FindOrRequestPrepassVariant(
                card, drawn.DrawVertexFlags, entry.topology, drawn.Choice.Keywords, rs.GetFrontFace());
            counts.PrepassHeadBuilt = unit && device.TryGetWarmGraphicsPipeline(unit->PipelineId, formats).IsValid();
        }
        for (int attempt = 0; attempt < kMaxFrames && variants.HasPipelineBuildsInFlight(card); ++attempt)
        {
            FrameReadback unread{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(true, unread));
        }
        ASSERT_FALSE(variants.HasPipelineBuildsInFlight(card)) << "the card's compiles did not settle";
        // Asked once, last: a published head is one a frame asked for.
        counts.AskedHeadWithoutInstanced =
            variants.FindOrRequestPrepassVariant(card, withoutInstanced.DrawVertexFlags, entry.topology,
                                                 withoutInstanced.Choice.Keywords, rs.GetFrontFace()) != nullptr;
    }

    // Compiles and builds the color pipeline the card's head tests the prepass's coverage with, for the
    // formats of the view's last world pass.
    static void BuildTheEqualPipeline(RenderServices& rs, const Material& card, const MeshGPUEntry& entry,
                                      ViewId viewId, GraphicsPipelineId& pipeline)
    {
        PipelineVariantCache& variants = rs.Materials().Variants();
        const PipelineFormatKey fk = rs.Views().GetViewWorldColorFormatKey(viewId);
        MeshGPUEntryBindings bindings{};
        ASSERT_TRUE(rs.GetMeshGPURegistry().TryGetDrawableBindings(entry, bindings));
        const auto key = variants.EnqueueColorVariantCompileForTesting(
            card, BoundStreamVertexFlags(entry, bindings, card.IgnoresVertexColor()), entry.topology,
            WorldEntityColorKeywords(MaterialKeyword::Instanced, card.GetVariantKey().materialKeywords,
                                     card.GetAlphaMode(), ReliefDepthSource::PrepassReadable),
            fk.RasterizationSamples, rs.GetFrontFace(), ColorDepthTest::EqualToPrepass);
        variants.SubmitPendingVariantCompiles();
        variants.ApplyPendingVariantPublishes();
        ASSERT_TRUE(variants.HasColorVariantForTesting(key));
        pipeline = variants.SnapshotColorVariantForTesting(key).CurrentPipelineId;
        ASSERT_TRUE(variants.EnsureConcreteWarm(card, pipeline, fk)) << "the Equal color pipeline did not build";
    }

    void ExpectEveryPrepassPixelDraws(TrunkMaterial trunk, MaterialDocument doc, uint32_t minCovered)
    {
        const RestoredShaderCompileProfile restoredProfile;
        std::string skipReason;
        std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
        if (!device)
            GTEST_SKIP() << skipReason;
        PairCounts counts{};
        const bool masked = doc.alphaMode == MaterialAlphaMode::Mask;
        ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), std::move(doc), trunk, PairMode::Compare, counts));
        EXPECT_GE(counts.Covered, minCovered) << "the trunk did not cover the target";
        EXPECT_EQ(counts.ColourOnlyUnmarked, 0u) << "the colour pass must mark every pixel it draws";
        EXPECT_EQ(counts.DifferingDepth, 0u)
            << counts.DifferingDepth << " of " << counts.Covered
            << " pixels: the prepass and the colour program wrote different depths";
        EXPECT_EQ(counts.Dropped, 0u)
            << counts.Dropped << " of " << counts.Covered
            << " pixels the prepass wrote failed the colour pass's depth test (holes)";
        if (masked)
        {
            EXPECT_TRUE(counts.CountedOnEqual)
                << "the counted Mask frame could draw with the nearer-or-equal pipeline: the Equal one was not built";
        }
        device->Shutdown();
    }
};

} // namespace

// The bark with the wind off: the modifier returns the position untouched
// and its envelope resolves to 0 m. The colour pass must draw every pixel the
// prepass wrote.
TEST_P(ZeroEnvelopeDepth, ABarkTrunkWithTheWindOffDrawsEveryPrepassPixelInItsColourPass)
{
    ExpectEveryPrepassPixelDraws(TrunkMaterial::BarkWindOff, OpaqueDocument("BarkWindOff"), kMinTrunkPixels);
}

// The bark with the wind on at amount 0: the envelope is 0 m and the modifier
// returns early on the amount.
TEST_P(ZeroEnvelopeDepth, ABarkTrunkWithTheWindOnAtZeroDrawsEveryPrepassPixelInItsColourPass)
{
    ExpectEveryPrepassPixelDraws(TrunkMaterial::BarkWindOnAtZero, OpaqueDocument("BarkWindOnAtZero"),
                                 kMinTrunkPixels);
}

// The control: a material with no modifier takes the shared prepass program.
TEST_P(ZeroEnvelopeDepth, APlainTrunkDrawsEveryPrepassPixelInItsColourPass)
{
    ExpectEveryPrepassPixelDraws(TrunkMaterial::Plain, OpaqueDocument("PlainTrunk"), kMinTrunkPixels);
}

// The color pass of a frame with no prepass reports the command slots its indirect-count draws
// reserve: each draw of a batch of two trunks reserves the batch's two slots, under the color pass's
// name and the view's slice.
TEST_P(ZeroEnvelopeDepth, TheColorPassReportsTheCommandSlotsItsIndirectDrawsReserve)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("PlainTrunk"), TrunkMaterial::Plain,
                                        PairMode::Compare, counts, 2u));
    device->Shutdown();

    const Rendering::IndirectSlotStats::Frame& frame = counts.ColorOnlySlots;
    ASSERT_EQ(frame.passes.size(), 1u) << "the color-only frame has one pass with indirect-count draws";
    const Rendering::IndirectSlotStats::Pass& color = frame.passes[0];
    EXPECT_STREQ(color.pass, "color");
    EXPECT_EQ(color.cascadeIndex, Rendering::GPUDrawStreamBuilder::kCascadeIndexNone);
    EXPECT_EQ(color.phase, static_cast<uint8_t>(Rendering::GPUDrawStreamBuilder::SlicePhase::A));
    EXPECT_GE(color.draws, 1u);
    EXPECT_EQ(color.reservedSlots, 2u * color.draws)
        << "each draw of the batch's segments reserves the batch's capacity: one slot for each of the two trunks";
    EXPECT_EQ(frame.draws, color.draws);
    EXPECT_EQ(frame.reservedSlots, color.reservedSlots);
}

// A Mask trunk: the prepass runs the cutoff on the material's own program and the colour pass tests the
// depth it wrote for equality (ColorDepthTest::EqualToPrepass). Every pixel the prepass kept must
// draw, at the depth the colour program writes without a prepass, with and without a vertex modifier.
TEST_P(ZeroEnvelopeDepth, AMaskedTrunkDrawsEveryPrepassPixelThroughTheEqualTest)
{
    ExpectEveryPrepassPixelDraws(TrunkMaterial::Plain, MaskDocument("MaskedTrunk"), kMinMaskedTrunkPixels);
}

TEST_P(ZeroEnvelopeDepth, AMaskedBarkTrunkWithTheWindOnAtZeroDrawsEveryPrepassPixelThroughTheEqualTest)
{
    ExpectEveryPrepassPixelDraws(TrunkMaterial::BarkWindOnAtZero, MaskDocument("MaskedBarkWindOnAtZero"),
                                 kMinMaskedTrunkPixels);
}

// While the prepass cannot draw a Mask head (its pipeline is still building), the colour pass tests
// nearer-or-equal for that head and still draws every pixel of it.
TEST_P(ZeroEnvelopeDepth, AMaskedTrunkWhosePrepassHeadIsStillBuildingDrawsInItsColorPass)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(
        DrawThePair(device.get(), MaskDocument("MaskedTrunkHeadBuilding"), TrunkMaterial::Plain, PairMode::HoldPrepassHead, counts));
    EXPECT_GE(counts.Covered, kMinMaskedTrunkPixels) << "the colour-only frame did not draw the trunk";
    EXPECT_EQ(counts.HeldPrepassDepth, 0u) << "the prepass drew the head whose pipeline was held";
    EXPECT_EQ(counts.MissingWhileHeld, 0u)
        << counts.MissingWhileHeld << " pixels the colour pass did not draw while the prepass head was building";
    device->Shutdown();
}

// Under 4x MSAA the Equal decision asks whether the prepass head is built for the prepass's 4x formats, and
// for no other sample count: a head built only for one sample would let the color pass test Equal while the
// 4x prepass head is still cold.
TEST_P(ZeroEnvelopeDepth, AMaskedTrunkUnderMultisamplingAsksForItsPrepassHeadAtTheDepthsSampleCount)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), MaskDocument("MaskedTrunk4x"), TrunkMaterial::Plain,
                                        PairMode::Multisampled, counts));
    EXPECT_TRUE(counts.PrepassHeadBuiltFor4x) << "the 4x prepass head was not built";
    EXPECT_FALSE(counts.PrepassHeadBuiltFor1x) << "the prepass head was asked for at one sample under 4x MSAA";
    device->Shutdown();
}

// A world pass declared without Instanced (a debug overlay's pipeline) still draws its entities through the
// instanced fetch, so the Equal decision asks for the Mask head the prepass draws, with Instanced.
TEST_P(ZeroEnvelopeDepth, AMaskedTrunkUnderAWorldPassWithoutInstancedAsksForTheHeadThePrepassDraws)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), MaskDocument("MaskedTrunkWithoutInstanced"),
                                        TrunkMaterial::Plain, PairMode::WorldPassWithoutInstanced, counts));
    EXPECT_TRUE(counts.PrepassHeadBuilt) << "the prepass head was not built";
    EXPECT_FALSE(counts.AskedHeadWithoutInstanced)
        << "the Equal decision asked for a prepass head without Instanced, which the prepass never draws";
    device->Shutdown();
}

INSTANTIATE_TEST_SUITE_P(Backends, ZeroEnvelopeDepth, ::testing::ValuesIn(TestUtils::GraphicsInterfacesInThisBuild()),
                         TestUtils::GraphicsInterfaceInstanceName);
