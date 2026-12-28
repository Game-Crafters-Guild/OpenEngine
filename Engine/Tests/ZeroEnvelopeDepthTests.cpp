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
//
// The same harness switches a view keyword on or off (the height fog, the ambient
// occlusion) while every pipeline build is held: the colour pass must keep
// drawing every pixel it drew before the switch, in the colour that the variant of
// the new keywords draws once it is built. The harness makes no contact shadow
// mask and no volumetric fog parameters, so the variants warmed for those terms
// are read from the variant cache after a scene warm.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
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
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"

#include "EngineLogCapture.h"
#include "HeldPipelineBuilds.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestGraphicsInterfaces.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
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
// A variant drawn with its shading term off by its inputs and the variant without the term differ by rounding
// only, in levels of an 8-bit channel.
constexpr int kSameShadingLevels = 2;
// The ambient light of the trunk in levels of an 8-bit channel: at least this much, so that a wrong bent normal shows.
constexpr int kLitTrunkLevels = 10;
// How long a scene warm's compiles and pipeline builds may take, and how often the test drives the variant cache's
// frame begin meanwhile.
constexpr std::chrono::seconds kWarmSettleTimeout{60};
constexpr std::chrono::milliseconds kWarmSettlePoll{2};
// The trunk's instance: a turn about y, a scale and a translation, as a placed tree has.
constexpr float kTrunkYaw = 0.6f;
constexpr float kTrunkScale = 1.7f;
const Mathematics::Vector3 kTrunkOrigin(23.4f, 1.3f, 37.9f);

// A tree sway vertex modifier written for this test. It reads the instance origin
// before its early return, and its envelope resolves to 0 m at treeWindScale 0.
// The bark material sets TREE_BARK, which removes the flutter along the normal.
constexpr std::string_view kTreeWindModifier = R"glsl(// Sways the mesh along a local direction.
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

// An environment with content whose lower hemisphere is black. Under a bake eye whose up points down, the diffuse
// ambient of a normal in the horizontal plane is the full ambient, and that of a normal that points up is none
// (GE_EnvironmentGroundVisibility), so the colour of a surface follows its bent normal.
class DarkLowerHemisphere final : public IEnvironmentSource
{
  public:
    const char* Name() const override { return "DarkLowerHemisphere"; }
    EnvironmentSourceIdentity Identity() const override { return {EnvironmentSourceKind::Sky}; }
    uint64_t InputDigest() const override { return 1u; }
    bool HasActiveContent() const override { return true; }
    float LowerHemisphereDarkness() const override { return 1.0f; }
    void ScheduleBake(const EnvironmentBakeContext&) override {}
};

// Gives the view a sun behind the trunk. Without a directional light the light block holds a zero direction, and
// the forward shader's normalize of it makes the colour NaN. The trunk's faces that the camera sees get no light.
void SubmitASunBehindTheTrunk(RenderServices& rs, ViewId viewId)
{
    ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.castsLight = 1u;
    sun.intensity = 1.0f;
    // The sun shines along the trunk's local -z, from behind the trunk toward the camera.
    sun.directionWS[0] = -std::sin(kTrunkYaw);
    sun.directionWS[2] = -std::cos(kTrunkYaw);
    rs.SubmitLight(kWorldId, sun);
    rs.WriteViewLightBuffer(viewId);
}

struct FrameReadback
{
    std::vector<uint32_t> DepthBits; // the depth target's raw bits per pixel
    std::vector<uint8_t> ColourAlpha; // the colour target's alpha per pixel
    std::vector<uint8_t> Colour;      // the colour target's RGBA8 bytes, 4 per pixel
};

// The largest difference of one 8-bit colour channel between `a` and `b` over the pixels that both drew.
int LargestColourDifference(const FrameReadback& a, const FrameReadback& b)
{
    int largest = 0;
    for (size_t pixel = 0; pixel < a.ColourAlpha.size(); ++pixel)
    {
        if (a.ColourAlpha[pixel] == 0u || b.ColourAlpha[pixel] == 0u)
            continue;
        for (size_t channel = 0; channel < 3u; ++channel)
        {
            const size_t byte = pixel * 4u + channel;
            largest = std::max(largest, std::abs(int{a.Colour[byte]} - int{b.Colour[byte]}));
        }
    }
    return largest;
}

// The largest 8-bit colour channel of `frame` over the pixels that it drew.
int BrightestColourChannel(const FrameReadback& frame)
{
    int brightest = 0;
    for (size_t pixel = 0; pixel < frame.ColourAlpha.size(); ++pixel)
    {
        if (frame.ColourAlpha[pixel] == 0u)
            continue;
        for (size_t channel = 0; channel < 3u; ++channel)
            brightest = std::max(brightest, int{frame.Colour[pixel * 4u + channel]});
    }
    return brightest;
}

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
        out.Colour = colour.pixels;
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
    uint32_t MissingAfterSwitch = 0; // pixels drawn before view keywords switched and not drawn after it
    uint32_t GtaoBindWarnings = 0;   // binder warnings that ge_gtao was unresolved in the frames after the switch
    uint32_t VersionBeforeSwitch = 0; // the card material's version in the frame before the switch
    uint32_t VersionAfterSwitch = 0;  // its version in the frames after the switch
    std::optional<uint32_t> ServedGenerationAfterSwitch; // the colour generation the last switched frame served
    int ColourDifferenceFromSettled = 0; // the largest channel difference of a switched frame from the settled frame
    int SettledBrightestChannel = 0;     // the largest colour channel of the settled frame
    uint32_t DrawsOnEarlierVariantWhileHeld = 0;  // the cache's count after the switched frames, builds held
    std::optional<uint32_t> DrawsOnEarlierVariantSettled; // the count once the switched variant is built and drawn
    bool CountedOnEqual = false;     // a Mask pair: its Equal pipeline was built before the counted frame drew
    bool PrepassHeadBuiltFor4x = false; // 4x frames: the prepass head's pipeline is built for the 4x formats
    bool PrepassHeadBuiltFor1x = false; // 4x frames: something asked for the head at one sample
    bool PrepassHeadBuilt = false;      // the prepass head's pipeline is built for one sample
    bool AskedHeadWithoutInstanced = false; // a prepass head without Instanced was asked for and published
    Rendering::IndirectSlotStats::Frame ColorOnlySlots; // the counted color-only frame's tally
};

// What DrawThePair draws: the pair it compares, the prepass head held, 4x frames only, prepass frames
// under a world pass declared without Instanced, or colour-only frames before and after a view keyword
// switches on while every pipeline build is held.
enum class PairMode : uint8_t
{
    Compare,
    HoldPrepassHead,
    Multisampled,
    WorldPassWithoutInstanced,
    SwitchOnViewKeyword,
};

// The world pass keywords before and after a view switches its shading effects. WarmBeforeSwitch draws until no
// pipeline build is in flight before the switch; RecompileAtSwitch recompiles the card material in the switch frame.
// Steady holds keywords that the world pass keeps on both sides; with IBL, the environment is DarkLowerHemisphere.
// CompareWithSettled draws, after the hold, until every build settles: that frame draws with the variant of the
// new keywords, and the frames after the switch are compared with it. WarmAfterRecompile recompiles the card after
// the warm and draws these keywords in place of Before until their variant of the new version draws.
struct ViewKeywordSwitch
{
    MaterialKeyword Before = MaterialKeyword::None;
    MaterialKeyword After = MaterialKeyword::None;
    bool WarmBeforeSwitch = false;
    bool RecompileAtSwitch = false;
    MaterialKeyword Steady = MaterialKeyword::None;
    bool CompareWithSettled = false;
    MaterialKeyword WarmAfterRecompile = MaterialKeyword::None;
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
    // With PairMode::SwitchOnViewKeyword, switches the world pass keywords as `keywordSwitch` says after the card draws
    // (DrawWhileTheSwitchedVariantBuilds).
    void DrawThePair(IDevice* device, MaterialDocument doc, TrunkMaterial trunk, PairMode mode, PairCounts& counts,
                     uint32_t trunkCount = 1u, const ViewKeywordSwitch& keywordSwitch = {})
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
        if (HasKeyword(keywordSwitch.Steady, MaterialKeyword::IBL))
        {
            ImageBasedLightingFeature& ibl = rs.EnsureFeature<ImageBasedLightingFeature>();
            ASSERT_TRUE(ibl.Initialize(device));
            ibl.SetEnvironmentSource(std::make_unique<DarkLowerHemisphere>());
            ibl.SetSkyBakeEye(Mathematics::Vector3(0.0f, -1.0f, 0.0f), 0.0f);
        }

        const GUID cardGuid = GUID::Generate();
        Material* card = rs.Materials().RegisterMaterialFromDocument(cardGuid, doc);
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

        MaterialKeyword worldPassKeywords =
            mode == PairMode::WorldPassWithoutInstanced ? MaterialKeyword::None
                                                        : MaterialKeyword::Instanced | keywordSwitch.Steady |
                                                              keywordSwitch.Before;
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
            if (keywordSwitch.CompareWithSettled)
                SubmitASunBehindTheTrunk(rs, viewId);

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
        if (mode == PairMode::SwitchOnViewKeyword)
        {
            ASSERT_NO_FATAL_FAILURE(
                DrawWhileTheSwitchedVariantBuilds(*device, rs, *card, cardGuid, doc, keywordSwitch, worldPassKeywords,
                                                  drawFrame, counts));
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

    // Draws colour-only frames until the card draws, then holds every pipeline build and switches the world pass
    // from `keywordSwitch.Before` to `keywordSwitch.After`, as a view does when an effect such as the height fog
    // goes on or off. The colour variant of the new keywords cannot build, so each frame after the switch must
    // still draw every pixel the frame before drew.
    template <class DrawFrame>
    static void DrawWhileTheSwitchedVariantBuilds(IDevice& device, RenderServices& rs, const Material& card,
                                                  const GUID& cardGuid, const MaterialDocument& doc,
                                                  const ViewKeywordSwitch& keywordSwitch,
                                                  MaterialKeyword& worldPassKeywords, DrawFrame& drawFrame,
                                                  PairCounts& counts)
    {
        FrameReadback before{};
        for (int attempt = 0; attempt < kMaxFrames; ++attempt)
        {
            ASSERT_NO_FATAL_FAILURE(drawFrame(false, before));
            if (before.ColourAlpha[static_cast<size_t>(kCentre) * kTargetSize + kCentre] != 0u)
                break;
        }
        ASSERT_NE(before.ColourAlpha[static_cast<size_t>(kCentre) * kTargetSize + kCentre], 0u)
            << "the frame before the switch did not draw the card";
        if (keywordSwitch.WarmBeforeSwitch)
        {
            // The builds the drawn variant asked for, and the variants warmed beside it, finish first.
            for (int attempt = 0; attempt < kMaxFrames && rs.Materials().Variants().HasAnyPipelineBuildsInFlight();
                 ++attempt)
                ASSERT_NO_FATAL_FAILURE(drawFrame(false, before));
            ASSERT_FALSE(rs.Materials().Variants().HasAnyPipelineBuildsInFlight())
                << "pipeline builds were still in flight before the switch";
        }
        counts.VersionBeforeSwitch = card.GetVersion();
        MaterialKeyword drawnBeforeSwitch = keywordSwitch.Before;
        if (keywordSwitch.WarmAfterRecompile != MaterialKeyword::None)
        {
            // The variant drawn so far keeps the old version; the variant of these keywords builds at the new one.
            rs.Materials().RecompileMaterialPipeline(cardGuid, doc);
            worldPassKeywords = (worldPassKeywords & ~drawnBeforeSwitch) | keywordSwitch.WarmAfterRecompile;
            drawnBeforeSwitch = keywordSwitch.WarmAfterRecompile;
            PipelineVariantCache& variants = rs.Materials().Variants();
            const uint32_t materialIndex = card.GetGpuSceneMaterialIndex();
            for (int attempt = 0; attempt < kMaxFrames &&
                                  (attempt == 0 || variants.HasAnyPipelineBuildsInFlight() ||
                                   variants.ServedGeneration(materialIndex, ServedPassClass::Color) != card.GetVersion());
                 ++attempt)
                ASSERT_NO_FATAL_FAILURE(drawFrame(false, before));
            ASSERT_EQ(variants.ServedGeneration(materialIndex, ServedPassClass::Color),
                      std::optional<uint32_t>(card.GetVersion()))
                << "the variant drawn after the recompile is not of the new version";
            ASSERT_FALSE(variants.HasAnyPipelineBuildsInFlight()) << "pipeline builds were still in flight";
        }

        std::vector<std::string> warnings;
        constexpr int kSwitchedFrames = 3;
        std::array<FrameReadback, kSwitchedFrames> switched{};
        {
            TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
            Testing::HeldPipelineBuilds held(device);
            if (keywordSwitch.RecompileAtSwitch)
                rs.Materials().RecompileMaterialPipeline(cardGuid, doc);
            counts.VersionAfterSwitch = card.GetVersion();
            worldPassKeywords = (worldPassKeywords & ~drawnBeforeSwitch) | keywordSwitch.After;
            for (FrameReadback& after : switched)
            {
                ASSERT_NO_FATAL_FAILURE(drawFrame(false, after));
                for (size_t i = 0; i < after.ColourAlpha.size(); ++i)
                    counts.MissingAfterSwitch += (before.ColourAlpha[i] != 0u && after.ColourAlpha[i] == 0u) ? 1u : 0u;
            }
            counts.ServedGenerationAfterSwitch =
                rs.Materials().Variants().ServedGeneration(card.GetGpuSceneMaterialIndex(), ServedPassClass::Color);
            // The last switched frame's start closed the frame before it, which drew while the builds were held.
            counts.DrawsOnEarlierVariantWhileHeld = rs.Materials().Variants().DrawsOnEarlierShadingVariant();
            Logger::Log::Flush();
            held.RunAll();
        }
        if (keywordSwitch.CompareWithSettled)
        {
            // The frames after the hold build the variant of the new keywords; the frame after the last build draws
            // with it.
            FrameReadback settled{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(false, settled));
            for (int attempt = 0; attempt < kMaxFrames && rs.Materials().Variants().HasAnyPipelineBuildsInFlight();
                 ++attempt)
                ASSERT_NO_FATAL_FAILURE(drawFrame(false, settled));
            ASSERT_FALSE(rs.Materials().Variants().HasAnyPipelineBuildsInFlight())
                << "pipeline builds were still in flight after the switch";
            ASSERT_NO_FATAL_FAILURE(drawFrame(false, settled));
            // This frame's start closed the frame that drew with the built variant.
            FrameReadback closing{};
            ASSERT_NO_FATAL_FAILURE(drawFrame(false, closing));
            counts.DrawsOnEarlierVariantSettled = rs.Materials().Variants().DrawsOnEarlierShadingVariant();
            for (const FrameReadback& after : switched)
                counts.ColourDifferenceFromSettled =
                    std::max(counts.ColourDifferenceFromSettled, LargestColourDifference(after, settled));
            counts.SettledBrightestChannel = BrightestColourChannel(settled);
            ::testing::Test::RecordProperty("colourDifferenceFromSettled", counts.ColourDifferenceFromSettled);
            ::testing::Test::RecordProperty("settledBrightestChannel", counts.SettledBrightestChannel);
        }
        for (const std::string& line : warnings)
            counts.GtaoBindWarnings += line.find("'ge_gtao'") != std::string::npos ? 1u : 0u;
        counts.Covered = 0;
        for (const uint8_t alpha : before.ColourAlpha)
            counts.Covered += alpha != 0u ? 1u : 0u;
        ::testing::Test::RecordProperty("covered", static_cast<int>(counts.Covered));
        ::testing::Test::RecordProperty("missingAfterSwitch", static_cast<int>(counts.MissingAfterSwitch));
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

    // What a scene warm of a blended card under the view terms built, once every compile and pipeline build settled:
    // the count of colour variants, and for each set of terms asked for, whether the variant without that set is
    // published and its pipeline built for the warmed formats.
    struct SettledWarm
    {
        size_t ColourVariants = 0;
        std::vector<bool> BuiltWithout;
    };

    // Warms the colour variant of a blended card under `viewTerms` as the scene warm does and drives the variant
    // cache's frame begin until nothing is in flight. Draws no frame.
    static void WarmABlendedCard(IDevice& device, MaterialKeyword viewTerms,
                                 std::span<const MaterialKeyword> withoutSets, SettledWarm& settled)
    {
        const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() / ("ge_zero_envelope_warm_" + GUID::Generate().ToString());
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(&device));
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = root / "Shaders";
        context.IncludeDirs = {shaderDir};
        rs.Materials().SetMaterialBuildContext(context);
        MaterialDocument doc = OpaqueDocument("WarmedOffTermsCard");
        doc.alphaMode = MaterialAlphaMode::Blend;
        Material* card = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
        ASSERT_NE(card, nullptr);
        rs.Materials().FlushAsyncMaterialCompiles();

        PipelineFormatKey formats{};
        formats.ColorCount = 1;
        formats.ColorFormats[0] = TextureFormat::RGBA8_UNORM;
        formats.DepthFormat = TextureFormat::D32_FLOAT;
        formats.RasterizationSamples = 1;
        const VertexAttributeFlags vertexFlags = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
        const MaterialKeyword passKeywords = MaterialKeyword::Instanced | viewTerms;
        PipelineVariantCache& variants = rs.Materials().Variants();
        variants.WarmColorVariant(*card, vertexFlags, PrimitiveTopology::TriangleList, passKeywords,
                                  FrontFace::CounterClockwise, ColorDepthTest::Material, formats);
        const auto deadline = std::chrono::steady_clock::now() + kWarmSettleTimeout;
        bool settledInTime = false;
        while (!settledInTime && std::chrono::steady_clock::now() < deadline)
        {
            variants.SubmitPendingVariantCompiles();
            variants.ApplyPendingVariantPublishes();
            variants.PruneSettledConcreteWarmWaits();
            settledInTime = !variants.HasAnyPipelineBuildsInFlight() && variants.PendingVariantCompileCount() == 0;
            if (!settledInTime)
                std::this_thread::sleep_for(kWarmSettlePoll);
        }
        ASSERT_TRUE(settledInTime) << "the warm's compiles and pipeline builds did not settle";

        settled.ColourVariants = variants.InstancedCount();
        // Asked last: the key a draw without the set asks for (the seam queues a compile, which never submits).
        for (const MaterialKeyword terms : withoutSets)
        {
            const MaterialKeyword without =
                NarrowColorPassKeywords(card->GetVariantKey().materialKeywords, passKeywords & ~terms);
            const PipelineVariantCache::InstancedVariantKey key = variants.EnqueueColorVariantCompileForTesting(
                *card, vertexFlags, PrimitiveTopology::TriangleList, without, formats.RasterizationSamples,
                FrontFace::CounterClockwise, ColorDepthTest::Material);
            const GraphicsPipelineId pipeline = variants.SnapshotColorVariantForTesting(key).CurrentPipelineId;
            settled.BuiltWithout.push_back(variants.HasColorVariantForTesting(key) &&
                                           device.TryGetWarmGraphicsPipeline(pipeline, formats).IsValid());
        }
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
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
            EXPECT_TRUE(counts.CountedOnEqual)
                << "the counted Mask frame could draw with the nearer-or-equal pipeline: the Equal one was not built";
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

// While the colour variant with the height fog builds, the first frames after the fog goes on draw the trunk
// with its variant without the fog: every pixel the frame before the switch drew is drawn.
TEST_P(ZeroEnvelopeDepth, ATrunkStaysDrawnWhileItsHeightFogVariantBuilds)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("FogSwitchTrunk"), TrunkMaterial::Plain,
                                        PairMode::SwitchOnViewKeyword, counts, 1u,
                                        {.After = MaterialKeyword::HeightFog}));
    EXPECT_GE(counts.Covered, kMinTrunkPixels) << "the frame before the switch did not draw the trunk";
    EXPECT_EQ(counts.MissingAfterSwitch, 0u)
        << counts.MissingAfterSwitch << " pixels were not drawn while the height fog variant was building";
    device->Shutdown();
}

// The other view keywords that add one shading term keep the trunk drawn in the same way while their
// variant builds: the ambient occlusion, the ray-traced shadow mask, DDGI, and two terms that go on in one
// frame. The contact shadows are not in the list: the world pass drops their keyword when no mask was made.
TEST_P(ZeroEnvelopeDepth, ATrunkStaysDrawnWhileTheVariantOfAnotherSwitchedShadingTermBuilds)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    constexpr std::array<std::pair<MaterialKeyword, std::string_view>, 4> kSwitched{{
        {MaterialKeyword::GTAO, "GTAO"},
        {MaterialKeyword::RTShadowMask, "RTShadowMask"},
        {MaterialKeyword::DDGI, "DDGI"},
        {MaterialKeyword::GTAO | MaterialKeyword::HeightFog, "GTAO and HeightFog"},
    }};
    for (const auto& [keyword, name] : kSwitched)
    {
        PairCounts counts{};
        ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("ShadingTermSwitchTrunk"),
                                            TrunkMaterial::Plain, PairMode::SwitchOnViewKeyword, counts, 1u,
                                            {.After = keyword}));
        EXPECT_GE(counts.Covered, kMinTrunkPixels) << name << ": the frame before the switch did not draw the trunk";
        EXPECT_EQ(counts.MissingAfterSwitch, 0u)
            << name << ": " << counts.MissingAfterSwitch << " pixels were not drawn while its variant was building";
    }
    device->Shutdown();
}

// While a switched shading term's variant builds, the cache counts the draws that show the view's earlier shading,
// so a capture can wait for the new picture; the count is 0 once the variant is built and drawn.
TEST_P(ZeroEnvelopeDepth, TheDrawsOnTheirEarlierShadingVariantAreCountedUntilTheVariantIsBuilt)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("CountedSwitchTrunk"), TrunkMaterial::Plain,
                                        PairMode::SwitchOnViewKeyword, counts, 1u,
                                        {.After = MaterialKeyword::HeightFog, .CompareWithSettled = true}));
    EXPECT_GT(counts.DrawsOnEarlierVariantWhileHeld, 0u)
        << "no draw was counted while the height fog variant was held";
    EXPECT_EQ(counts.DrawsOnEarlierVariantSettled, std::optional<uint32_t>(0u))
        << "draws were still counted after the height fog variant was built";
    device->Shutdown();
}

// When the height fog or the ambient occlusion goes off and only the variant with the effect is built, the frames
// after the switch draw the trunk with that variant: the world pass binds the effect's inputs in their off state
// (the fog parameters at no fog, ge_gtao at (0,0,0,1)), so the term adds nothing. ge_gtao is never unresolved.
TEST_P(ZeroEnvelopeDepth, ATrunkStaysDrawnWhenAShadingTermGoesOffBeforeItsVariantWithoutTheTermIsBuilt)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    constexpr std::array<std::pair<MaterialKeyword, std::string_view>, 3> kSwitchedOff{{
        {MaterialKeyword::HeightFog, "HeightFog"},
        {MaterialKeyword::GTAO, "GTAO"},
        {MaterialKeyword::GTAO | MaterialKeyword::HeightFog, "GTAO and HeightFog"},
    }};
    for (const auto& [keyword, name] : kSwitchedOff)
    {
        PairCounts counts{};
        ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("ShadingTermOffTrunk"),
                                            TrunkMaterial::Plain, PairMode::SwitchOnViewKeyword, counts, 1u,
                                            {.Before = keyword}));
        EXPECT_GE(counts.Covered, kMinTrunkPixels) << name << ": the frame before the switch did not draw the trunk";
        EXPECT_EQ(counts.MissingAfterSwitch, 0u)
            << name << ": " << counts.MissingAfterSwitch << " pixels were not drawn after the effect went off";
        EXPECT_EQ(counts.GtaoBindWarnings, 0u) << name << ": the binder found no ge_gtao in the world pass";
        EXPECT_EQ(counts.ServedGenerationAfterSwitch, std::optional<uint32_t>(counts.VersionAfterSwitch))
            << name << ": the served generation is not the version of the variant drawn";
    }
    device->Shutdown();
}

// The variant with the height fog or the ambient occlusion, drawn after the effect goes off, shades the trunk as the
// variant without the effect does once it is built. Under an environment that lights a normal by its direction, the
// ge_gtao the world pass binds when the effect is off leaves the bent normal at the shading normal.
TEST_P(ZeroEnvelopeDepth, ATrunkDrawnWithItsVariantFromBeforeAShadingTermGoesOffLooksAsWithTheVariantWithoutTheTerm)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    constexpr std::array<std::pair<MaterialKeyword, std::string_view>, 3> kSwitchedOff{{
        {MaterialKeyword::HeightFog, "HeightFog"},
        {MaterialKeyword::GTAO, "GTAO"},
        {MaterialKeyword::GTAO | MaterialKeyword::HeightFog, "GTAO and HeightFog"},
    }};
    // A dielectric: its diffuse ambient is the term that the bent normal turns.
    MaterialDocument doc = OpaqueDocument("ShadingTermOffColourTrunk");
    doc.properties["metallic"] = 0.0f;
    for (const auto& [keyword, name] : kSwitchedOff)
    {
        PairCounts counts{};
        ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), doc, TrunkMaterial::Plain, PairMode::SwitchOnViewKeyword,
                                            counts, 1u,
                                            {.Before = keyword,
                                             .Steady = MaterialKeyword::IBL,
                                             .CompareWithSettled = true}));
        EXPECT_GE(counts.Covered, kMinTrunkPixels) << name << ": the frame before the switch did not draw the trunk";
        EXPECT_EQ(counts.MissingAfterSwitch, 0u)
            << name << ": " << counts.MissingAfterSwitch << " pixels were not drawn after the effect went off";
        EXPECT_GE(counts.SettledBrightestChannel, kLitTrunkLevels)
            << name << ": the environment did not light the trunk, so the colours cannot show the bent normal";
        EXPECT_LE(counts.ColourDifferenceFromSettled, kSameShadingLevels)
            << name << ": the variant with the effect, drawn with the effect off, differs from the variant without it";
    }
    device->Shutdown();
}

// When the ray-traced shadow mask goes off, the variant without it was warmed beside the variant the trunk drew
// with, so the frames after the switch draw the trunk while every pipeline build is held.
TEST_P(ZeroEnvelopeDepth, ATrunkStaysDrawnWhenTheRayTracedShadowMaskGoesOff)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("RtMaskOffTrunk"), TrunkMaterial::Plain,
                                        PairMode::SwitchOnViewKeyword, counts, 1u,
                                        {.Before = MaterialKeyword::RTShadowMask, .WarmBeforeSwitch = true}));
    EXPECT_GE(counts.Covered, kMinTrunkPixels) << "the frame before the switch did not draw the trunk";
    EXPECT_EQ(counts.MissingAfterSwitch, 0u)
        << counts.MissingAfterSwitch << " pixels were not drawn after the ray-traced shadow mask went off";
    device->Shutdown();
}

// One effect goes on and another goes off in the same frame (the height fog off, the ambient occlusion on): the
// frames after the switch draw the trunk with its variant from before the switch.
TEST_P(ZeroEnvelopeDepth, ATrunkStaysDrawnWhenOneShadingTermGoesOnAndAnotherGoesOffInOneFrame)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("TermsCrossTrunk"), TrunkMaterial::Plain,
                                        PairMode::SwitchOnViewKeyword, counts, 1u,
                                        {.Before = MaterialKeyword::HeightFog, .After = MaterialKeyword::GTAO}));
    EXPECT_GE(counts.Covered, kMinTrunkPixels) << "the frame before the switch did not draw the trunk";
    EXPECT_EQ(counts.MissingAfterSwitch, 0u)
        << counts.MissingAfterSwitch << " pixels were not drawn after the effects switched";
    device->Shutdown();
}

// The material recompiles in the frame the height fog goes off: no variant of the new version is built, so the
// frames after the switch draw the trunk with the fog variant of the old version, and the served-generation
// record names that old version, not the material's current one.
TEST_P(ZeroEnvelopeDepth, ATrunkStaysDrawnWithItsOldVersionWhenItRecompilesAsTheHeightFogGoesOff)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("FogOffRecompileTrunk"), TrunkMaterial::Plain,
                                        PairMode::SwitchOnViewKeyword, counts, 1u,
                                        {.Before = MaterialKeyword::HeightFog, .RecompileAtSwitch = true}));
    EXPECT_GE(counts.Covered, kMinTrunkPixels) << "the frame before the switch did not draw the trunk";
    ASSERT_NE(counts.VersionAfterSwitch, counts.VersionBeforeSwitch) << "the material did not recompile";
    EXPECT_EQ(counts.MissingAfterSwitch, 0u)
        << counts.MissingAfterSwitch << " pixels were not drawn after the fog went off and the material recompiled";
    EXPECT_EQ(counts.ServedGenerationAfterSwitch, std::optional<uint32_t>(counts.VersionBeforeSwitch))
        << "the served generation is not the version of the variant drawn";
    device->Shutdown();
}

// After a recompile, the trunk's ambient occlusion variant is warm at the old version and its height fog variant at
// the new one. When both effects are off, the frames after the switch draw with the variant of the new version,
// though the fallback finds the variant of the old version first.
TEST_P(ZeroEnvelopeDepth, ATrunkDrawsWithItsCurrentVersionBeforeAnOlderOneWhenItsShadingTermsGoOffAfterARecompile)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    PairCounts counts{};
    ASSERT_NO_FATAL_FAILURE(DrawThePair(device.get(), OpaqueDocument("CurrentBeforeOlderTrunk"), TrunkMaterial::Plain,
                                        PairMode::SwitchOnViewKeyword, counts, 1u,
                                        {.Before = MaterialKeyword::GTAO,
                                         .WarmBeforeSwitch = true,
                                         .WarmAfterRecompile = MaterialKeyword::HeightFog}));
    EXPECT_GE(counts.Covered, kMinTrunkPixels) << "the frame before the switch did not draw the trunk";
    ASSERT_NE(counts.VersionAfterSwitch, counts.VersionBeforeSwitch) << "the material did not recompile";
    EXPECT_EQ(counts.MissingAfterSwitch, 0u)
        << counts.MissingAfterSwitch << " pixels were not drawn after the effects went off";
    EXPECT_EQ(counts.ServedGenerationAfterSwitch, std::optional<uint32_t>(counts.VersionAfterSwitch))
        << "a variant of the old version drew while a variant of the current version was warm";
    device->Shutdown();
}

// Beside a colour key, a scene warm builds the variant without each warmed-off term the key holds, and without each
// pair that one action turns off when the key holds both: at most 2 more variants than the key has warmed-off terms,
// never one for every subset. No pass makes a key with three or four of these terms; their rows pin the bound.
TEST_P(ZeroEnvelopeDepth, AScenesWarmBuildsAtMostTwoMoreVariantsThanTheWarmedOffTermsOfAColourKey)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    struct WarmCount
    {
        MaterialKeyword Terms;
        size_t WarmedBeside; // variants warmed beside the key
        std::string_view Name;
    };
    constexpr std::array<WarmCount, 5> kCounts{{
        {MaterialKeyword::RTShadowMask, 1u, "one term"},
        {MaterialKeyword::RTShadowMask | MaterialKeyword::ScreenSpaceShadows, 3u, "a pair"},
        {MaterialKeyword::RTShadowMask | MaterialKeyword::VolumetricFog, 2u, "two terms of two pairs"},
        {MaterialKeyword::RTShadowMask | MaterialKeyword::ScreenSpaceShadows | MaterialKeyword::VolumetricFog, 4u,
         "three terms"},
        {MaterialKeyword::RTShadowMask | MaterialKeyword::ScreenSpaceShadows | MaterialKeyword::VolumetricFog |
             MaterialKeyword::VolumetricClouds,
         6u, "four terms"},
    }};
    for (const WarmCount& row : kCounts)
    {
        SettledWarm settled{};
        ASSERT_NO_FATAL_FAILURE(WarmABlendedCard(*device, row.Terms, {}, settled));
        EXPECT_EQ(settled.ColourVariants, 1u + row.WarmedBeside)
            << row.Name << ": the warm built " << settled.ColourVariants << " colour variants";
    }
    device->Shutdown();
}

// A sun that stops casting shadows turns off the ray-traced shadow mask and the contact shadows in one frame: the
// variant without both is built beside the key that holds both.
TEST_P(ZeroEnvelopeDepth, AScenesWarmBuildsTheVariantWithoutTheRayTracedMaskAndTheContactShadowsTogether)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    constexpr MaterialKeyword kSunShadows = MaterialKeyword::RTShadowMask | MaterialKeyword::ScreenSpaceShadows;
    constexpr std::array<MaterialKeyword, 1> kWithout{kSunShadows};
    SettledWarm settled{};
    ASSERT_NO_FATAL_FAILURE(WarmABlendedCard(*device, kSunShadows, kWithout, settled));
    EXPECT_TRUE(settled.BuiltWithout[0]) << "the variant without the mask and the contact shadows is not built";
    device->Shutdown();
}

// A disabled volume turns off the volumetric fog and clouds of a blended surface in one frame: the variant without
// both is built beside the key that holds both.
TEST_P(ZeroEnvelopeDepth, AScenesWarmBuildsTheVariantWithoutTheVolumetricFogAndCloudsTogether)
{
    const RestoredShaderCompileProfile restoredProfile;
    std::string skipReason;
    std::unique_ptr<IDevice> device = CreateDevice(GetParam(), skipReason);
    if (!device)
        GTEST_SKIP() << skipReason;
    constexpr MaterialKeyword kVolumetrics = MaterialKeyword::VolumetricFog | MaterialKeyword::VolumetricClouds;
    constexpr std::array<MaterialKeyword, 1> kWithout{kVolumetrics};
    SettledWarm settled{};
    ASSERT_NO_FATAL_FAILURE(WarmABlendedCard(*device, kVolumetrics, kWithout, settled));
    EXPECT_TRUE(settled.BuiltWithout[0]) << "the variant without the volumetric fog and clouds is not built";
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
