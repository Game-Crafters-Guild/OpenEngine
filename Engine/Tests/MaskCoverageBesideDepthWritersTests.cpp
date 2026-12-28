// A Mask head that the camera prepass drew tests depth Equal in the colour pass, so its cut-away texels fail
// the depth test before the fragment shader runs. A forward draw that writes its own depth in the colour pass
// (ForwardDrawDepth::ColourPass: grass without a prepass head, terrain before its head is built) keeps the
// view's depth attached writable. The Equal test does not sample the depth, so the head tests Equal there too.
//
// The rendered tests draw two stacked cutout cards over an opaque wall through the engine's world path, with the
// camera prepass and a depth-writing forward draw in the view. The cards' cuts interlock, so each pixel of the
// card area keeps one texel. They read the colour pass's fragment runs (pipeline statistics), the pixels against
// a frame whose depth stays read-only or that has no prepass, the head's draw while its prepass pipeline is still
// building, and the heap requests of a warm world pass declare.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Core/Time.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/PrepassTestedHeadSet.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/MatrixOps.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"

#include "FramePools.h"
#include "HeldPipelineBuilds.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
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
using GameEngine::Rendering::RenderGraph::Test::FramePools;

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
constexpr uint64_t kWorldId = 13u;
// Reverse-Z depth under the identity camera: NDC z is the world z, and the larger value is the nearer surface.
constexpr float kNearWriterDepth = 0.8f;
constexpr float kFrontCardDepth = 0.6f;
constexpr float kBackCardDepth = 0.5f;
constexpr float kBetweenWriterDepth = 0.35f;
constexpr float kWallDepth = 0.2f;
// The cards are a checker of kCells by kCells cells over [-kCardExtent, kCardExtent], one rectangle each, so no
// vertex alpha is interpolated across a cut.
constexpr uint32_t kCells = 8u;
constexpr float kCardExtent = 0.75f;
// Compiles publish at a later frame begin and pipelines build on workers: frames repeat until both settle.
constexpr int kMaxFrames = 40;
constexpr int kMinFrames = 4;
// Pipeline-statistics results resolve when the frame slot returns, a few frame begins later.
constexpr int kMaxResolveFrames = 8;
// The pipelines that draw the same surface in both arms give the same 8-bit colour; a level covers rounding.
constexpr int kColourTolerance = 1;

// A card's vertex modifier. The prepass draws a modified Mask head on the material's own program, so the colour
// pass's Equal test passes only where both programs give the same depth bits.
enum class CardModifier
{
    None,
    Bend,             // x^2 pushes the card's sides back by up to 0.017 in depth, less than the gaps between surfaces
    Sway,             // the deformation clock sways the card in depth, as a wind modifier does
    UnprovidedBuffer, // reads a storage buffer that no pass provides, so each bind of the card drops its draw
};

constexpr std::string_view kBendModifier = R"glsl(// Bends the card away from the camera toward its sides.
vec3 ModifyVertex(vec3 position, inout InstanceData inst)
{
    return position - vec3(0.0, 0.0, 0.03 * position.x * position.x);
}
)glsl";

constexpr std::string_view kSwayModifier = R"glsl(// Sways the card in depth with the deformation clock.
// @deformationEnvelope 0.2
vec3 ModifyVertex(vec3 position, inout InstanceData inst)
{
    float sway = sin(inst.deformationTimeSeconds * 2.3 + position.x * 5.0 + position.y * 3.0);
    return position + vec3(0.13 * sway * position.y, 0.0, 0.04 * sway);
}
)glsl";

constexpr std::string_view kUnprovidedBufferModifier = R"glsl(// Reads a buffer that no pass provides.
layout(std430, set = 0, binding = 63) readonly buffer UnprovidedSwayData { float Amount; } UnprovidedSway;
vec3 ModifyVertex(vec3 position, inout InstanceData inst)
{
    return position + vec3(0.0, 0.0, UnprovidedSway.Amount * 0.001);
}
)glsl";

const char* ModifierFile(CardModifier modifier)
{
    switch (modifier)
    {
        case CardModifier::Bend:
            return "card_bend.glsl";
        case CardModifier::Sway:
            return "card_sway.glsl";
        case CardModifier::UnprovidedBuffer:
            return "card_unprovided_buffer.glsl";
        case CardModifier::None:
            break;
    }
    return "";
}

std::string_view ModifierSource(CardModifier modifier)
{
    switch (modifier)
    {
        case CardModifier::Bend:
            return kBendModifier;
        case CardModifier::Sway:
            return kSwayModifier;
        case CardModifier::UnprovidedBuffer:
            return kUnprovidedBufferModifier;
        case CardModifier::None:
            break;
    }
    return {};
}

// An environment with content. Under a bake eye whose up points down, a surface that faces the camera gets the full
// ambient, so each surface shows its own colour. Without an environment every frame reads black.
class DarkLowerHemisphere final : public IEnvironmentSource
{
  public:
    const char* Name() const override { return "MaskCoverageWriters.DarkLowerHemisphere"; }
    EnvironmentSourceIdentity Identity() const override { return {EnvironmentSourceKind::Sky}; }
    uint64_t InputDigest() const override { return 1u; }
    bool HasActiveContent() const override { return true; }
    float LowerHemisphereDarkness() const override { return 1.0f; }
    void ScheduleBake(const EnvironmentBakeContext&) override {}
};

// The push constants of a non-instanced colour draw (adapter_vertex.glsl, PC).
struct ForwardDrawConstants
{
    Matrix4x4 Model = Matrix4x4::Identity();
    Vector4 NormalColumn0{1.0f, 0.0f, 0.0f, 0.0f};
    Vector4 NormalColumn1{0.0f, 1.0f, 0.0f, 0.0f};
    Vector4 NormalColumn2{0.0f, 0.0f, 1.0f, 0.0f};
    Vector4 Extra{}; // x: the material index as uint bits
};

// Where the depth-writing forward draw is and how it reaches the view.
enum class DepthWriter
{
    None,              // no forward draw: the colour pass attaches the prepass's depth read-only
    EmptyColourPass,   // a forward draw with no geometry that writes its own depth: the depth stays writable
    NearColourPass,    // an opaque quad over the left half, nearer than the cards, writing depth in the colour pass
    BetweenColourPass, // the same quad between the back card and the wall
    NearEntity,        // the near quad as an entity: the prepass writes its depth, the depth stays read-only
    BetweenEntity,     // the between quad as an entity
};

bool WriterIsQuad(DepthWriter writer)
{
    return writer != DepthWriter::None && writer != DepthWriter::EmptyColourPass;
}

bool WriterKeepsDepthWritable(DepthWriter writer)
{
    return writer == DepthWriter::EmptyColourPass || writer == DepthWriter::NearColourPass ||
           writer == DepthWriter::BetweenColourPass;
}

float WriterDepth(DepthWriter writer)
{
    return writer == DepthWriter::NearColourPass || writer == DepthWriter::NearEntity ? kNearWriterDepth
                                                                                      : kBetweenWriterDepth;
}

struct SceneSpec
{
    DepthWriter Writer = DepthWriter::None;
    uint32_t Samples = 1u;
    bool TwoCards = true;
    bool Wall = true;
    CardModifier FrontCardModifier = CardModifier::None;
    CardModifier BackCardModifier = CardModifier::None;
    bool Prepass = true; // without it the colour pass writes its own depth and no head tests Equal
    // A world pass without Instanced draws a mesh-backed forward draw through the push constants; its entities
    // still fetch their instances (ZeroEnvelopeDepth, AMaskedTrunkUnderAWorldPassWithoutInstanced...). IBL lights
    // the surfaces with the environment.
    MaterialKeyword WorldPassKeywords = MaterialKeyword::Instanced | MaterialKeyword::IBL;
    // A second view of the same surfaces with the prepass and no forward draw: its depth stays read-only.
    bool SecondView = false;
};

struct SettledFrame
{
    std::vector<uint8_t> Colour; // RGBA8, resolved when multisampled
    ReliefDepthSource Source = ReliefDepthSource::NoPrepass;
    bool StatisticsSupported = false;
    std::optional<uint64_t> InstanceFragments; // the colour pass's entity draws; none without statistics
    bool EqualPublished = false;               // the front card's Equal colour variant is published
    bool EqualTestsEqualAndWritesNone = false;
};

TextureDesc TargetDesc(TextureFormat format, uint32_t usage, uint32_t samples)
{
    TextureDesc desc{};
    desc.width = kTargetSize;
    desc.height = kTargetSize;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = samples;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = usage;
    return desc;
}

// One axis-aligned rectangle at depth z facing the camera, appended as two triangles with vertex alpha `alpha`.
void AppendRectangle(Mesh& mesh, float x0, float y0, float x1, float y1, float z, float alpha)
{
    const uint32_t base = static_cast<uint32_t>(mesh.Vertices.size());
    for (const auto& [x, y] : std::array<std::pair<float, float>, 4>{{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}})
    {
        Vertex v{};
        v.Position[0] = x;
        v.Position[1] = y;
        v.Position[2] = z;
        v.Normal[2] = -1.0f; // faces the camera, which looks down +Z
        mesh.Vertices.push_back(v);
        mesh.Color0.insert(mesh.Color0.end(), {1.0f, 1.0f, 1.0f, alpha});
    }
    for (const uint32_t index : {0u, 1u, 2u, 0u, 2u, 3u})
        mesh.Indices.push_back(base + index);
}

// The bounds of a mesh that lies in the rectangle from (x0, y0) to (x1, y1) at depth z.
void SetRectangleBounds(Mesh& mesh, float x0, float y0, float x1, float y1, float z)
{
    mesh.MinBounds[0] = x0;
    mesh.MinBounds[1] = y0;
    mesh.MinBounds[2] = z;
    mesh.MaxBounds[0] = x1;
    mesh.MaxBounds[1] = y1;
    mesh.MaxBounds[2] = z;
}

// A cutout card: a checker of kept (vertex alpha 1) and cut (vertex alpha 0) cells; `phase` 1 swaps them.
Mesh MakeCardMesh(const char* name, float z, uint32_t phase)
{
    Mesh mesh{};
    mesh.Name = name;
    const float cell = 2.0f * kCardExtent / static_cast<float>(kCells);
    for (uint32_t row = 0; row < kCells; ++row)
        for (uint32_t column = 0; column < kCells; ++column)
        {
            const float x0 = -kCardExtent + cell * static_cast<float>(column);
            const float y0 = -kCardExtent + cell * static_cast<float>(row);
            const float alpha = (row + column + phase) % 2u == 0u ? 1.0f : 0.0f;
            AppendRectangle(mesh, x0, y0, x0 + cell, y0 + cell, z, alpha);
        }
    SetRectangleBounds(mesh, -kCardExtent, -kCardExtent, kCardExtent, kCardExtent, z);
    return mesh;
}

Mesh MakeQuadMesh(const char* name, float x0, float x1, float z)
{
    Mesh mesh{};
    mesh.Name = name;
    AppendRectangle(mesh, x0, -1.0f, x1, 1.0f, z, 1.0f);
    SetRectangleBounds(mesh, x0, -1.0f, x1, 1.0f, z);
    return mesh;
}

MaterialDocument SurfaceDocument(const char* name, MaterialAlphaMode alphaMode, std::vector<float> baseColor)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = alphaMode;
    doc.doubleSided = true;
    doc.properties["baseColor"] = std::move(baseColor);
    if (alphaMode == MaterialAlphaMode::Mask)
        doc.properties["alphaCutoff"] = 0.5f;
    return doc;
}

GPUInstance MakeInstance(RenderServices& rs, const MeshGPUEntry& entry, const Material& material, const Mesh& mesh)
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
    instance.boundingCenter = Vector3((mesh.MinBounds[0] + mesh.MaxBounds[0]) * 0.5f,
                                      (mesh.MinBounds[1] + mesh.MaxBounds[1]) * 0.5f,
                                      (mesh.MinBounds[2] + mesh.MaxBounds[2]) * 0.5f);
    instance.boundingRadius = 1.5f;
    return instance;
}

// A sun that shines from the camera into the scene: without a directional light the forward shader's light
// direction is zero and its normalize makes the colour NaN.
void SubmitASunBehindTheCamera(RenderServices& rs, ViewId viewId)
{
    ExtractedLight sun{};
    sun.type = Components::LightType::Directional;
    sun.castsLight = 1u;
    sun.intensity = 1.0f;
    sun.directionWS[2] = 1.0f;
    rs.SubmitLight(kWorldId, sun);
    rs.WriteViewLightBuffer(viewId);
}

// The fragment runs of scope row `name` when its counters were measured; none while they are not resolved.
std::optional<uint64_t> MeasuredScopeFragments(const RenderGraph::RGFrame::RGProfilingSnapshot& profiling,
                                               const std::string& name)
{
    for (const RenderGraph::RGFrame::RGScopeTiming& scope : profiling.Scopes)
        if (name == scope.Name && scope.StatisticsState == RenderGraph::RGFrame::RGPassStatisticsState::Measured)
            return scope.Statistics.FragmentShaderInvocations;
    return std::nullopt;
}

// The pixels that a colour draw wrote: the clear leaves alpha 0.
uint32_t DrawnPixels(const std::vector<uint8_t>& colour)
{
    uint32_t drawn = 0;
    for (size_t pixel = 0; pixel * 4u < colour.size(); ++pixel)
        drawn += colour[pixel * 4u + 3u] != 0u ? 1u : 0u;
    return drawn;
}

// The distinct colours of the pixels that a colour draw wrote.
uint32_t DistinctColours(const std::vector<uint8_t>& colour)
{
    std::vector<uint32_t> colours;
    for (size_t pixel = 0; pixel * 4u < colour.size(); ++pixel)
        if (colour[pixel * 4u + 3u] != 0u)
            colours.push_back(uint32_t{colour[pixel * 4u]} | uint32_t{colour[pixel * 4u + 1u]} << 8u |
                              uint32_t{colour[pixel * 4u + 2u]} << 16u);
    std::sort(colours.begin(), colours.end());
    return static_cast<uint32_t>(std::unique(colours.begin(), colours.end()) - colours.begin());
}

// The pixels whose red channel is more than twice the green one: the front card's colour, which no other surface has.
uint32_t FrontCardPixels(const std::vector<uint8_t>& colour)
{
    uint32_t pixels = 0;
    for (size_t pixel = 0; pixel * 4u < colour.size(); ++pixel)
        pixels += colour[pixel * 4u + 3u] != 0u && colour[pixel * 4u] > 2u * colour[pixel * 4u + 1u] ? 1u : 0u;
    return pixels;
}

// The pixels whose blue channel is more than twice the red and the green ones: the writer's colour.
uint32_t WriterPixels(const std::vector<uint8_t>& colour)
{
    uint32_t pixels = 0;
    for (size_t pixel = 0; pixel * 4u < colour.size(); ++pixel)
        pixels += colour[pixel * 4u + 3u] != 0u && colour[pixel * 4u + 2u] > 2u * colour[pixel * 4u] &&
                          colour[pixel * 4u + 2u] > 2u * colour[pixel * 4u + 1u]
                      ? 1u
                      : 0u;
    return pixels;
}

// The pixels whose colour differs between `a` and `b` by more than kColourTolerance in a channel, or whose
// alpha differs.
uint32_t DifferingPixels(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    uint32_t differing = 0;
    for (size_t pixel = 0; pixel * 4u < a.size() && pixel * 4u < b.size(); ++pixel)
    {
        bool differs = a[pixel * 4u + 3u] != b[pixel * 4u + 3u];
        for (size_t channel = 0; channel < 3u; ++channel)
            differs = differs || std::abs(int{a[pixel * 4u + channel]} - int{b[pixel * 4u + channel]}) > kColourTolerance;
        differing += differs ? 1u : 0u;
    }
    return differing;
}

class MaskCoverageBesideDepthWriters : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No graphics device available";
        m_ShaderDir = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(m_ShaderDir)) << "staged shader tree not found: " << m_ShaderDir.string();
    }

    void TearDown() override
    {
        if (m_Device)
            m_Device->Shutdown();
    }

    // The scene of `spec`: its materials, meshes, instances and view, in a fresh RenderServices.
    struct Scene
    {
        RenderServices Services;
        std::filesystem::path CacheRoot;
        ViewId View{};
        ViewId SecondView{}; // SceneSpec::SecondView
        Material* FrontCard = nullptr;
        MaterialDocument FrontCardDocument;
        MeshGPUHandle FrontCardMesh{};
        MeshGPUKey FrontCardMeshKey{};
        std::vector<Material*> Materials;
        std::vector<Mesh> Meshes;
        std::vector<WorldSubmissionRecord> Submissions;
        DrawCommand Writer{};
        ForwardDrawConstants WriterConstants{};
    };

    // Registers a surface's material and mesh; an `entity` surface also gets an instance and a submission.
    static std::pair<Material*, MeshGPUHandle> AddSurface(Scene& scene, const MaterialDocument& document, Mesh mesh,
                                                          const MeshGPUKey& meshKey, bool entity)
    {
        RenderServices& rs = scene.Services;
        Material* material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), document);
        scene.Meshes.push_back(std::move(mesh));
        const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh(meshKey, scene.Meshes.back());
        const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(handle);
        if (!material || !entry)
            return {nullptr, handle};
        scene.Materials.push_back(material);
        if (entity)
            scene.Submissions.push_back(
                {scene.View, handle, material,
                 rs.GetGPUScene()->AddInstance(MakeInstance(rs, *entry, *material, scene.Meshes.back())),
                 RenderLayerMask::Default(), 0u});
        return {material, handle};
    }

    // Adds a mirrored instance of the front card at its place. The x scale of -1 swaps its kept and cut cells.
    static void AddMirroredFrontCard(Scene& scene)
    {
        RenderServices& rs = scene.Services;
        const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(scene.FrontCardMesh);
        ASSERT_NE(entry, nullptr);
        GPUInstance instance = MakeInstance(rs, *entry, *scene.FrontCard, scene.Meshes.front());
        instance.transform = Mathematics::MakeScale(Vector3(-1.0f, 1.0f, 1.0f));
        instance.prevTransform = instance.transform;
        instance.normalMatrixCol0 = Vector3(-1.0f, 0.0f, 0.0f);
        instance.flags |= kInstanceFlagMirrored;
        scene.Submissions.push_back({scene.View, scene.FrontCardMesh, scene.FrontCard,
                                     rs.GetGPUScene()->AddInstance(instance), RenderLayerMask::Default(), 0u});
    }

    void BuildScene(const SceneSpec& spec, Scene& scene)
    {
        RenderServices& rs = scene.Services;
        ASSERT_TRUE(rs.Initialize(m_Device.get()));
        ASSERT_NE(rs.GetGPUScene(), nullptr);
        scene.CacheRoot =
            std::filesystem::temp_directory_path() / ("ge_mask_coverage_writers_" + GUID::Generate().ToString());
        MaterialBuildContext context{};
        context.AdapterShaderDir = m_ShaderDir;
        context.CacheRoot = scene.CacheRoot / "Shaders";
        context.IncludeDirs = {m_ShaderDir};
        if (spec.FrontCardModifier != CardModifier::None || spec.BackCardModifier != CardModifier::None)
        {
            const std::filesystem::path modifiers = scene.CacheRoot / "Modifiers";
            std::filesystem::create_directories(modifiers);
            for (const CardModifier modifier : {spec.FrontCardModifier, spec.BackCardModifier})
                if (modifier != CardModifier::None)
                {
                    std::ofstream out(modifiers / ModifierFile(modifier), std::ios::binary | std::ios::trunc);
                    out << ModifierSource(modifier);
                }
            NotifyShaderSourcesChanged();
            context.ProjectRoots = {modifiers};
        }
        rs.Materials().SetMaterialBuildContext(context);
        ImageBasedLightingFeature& ibl = rs.EnsureFeature<ImageBasedLightingFeature>();
        ASSERT_TRUE(ibl.Initialize(m_Device.get()));
        ibl.SetEnvironmentSource(std::make_unique<DarkLowerHemisphere>());
        ibl.SetSkyBakeEye(Vector3(0.0f, -1.0f, 0.0f), 0.0f);

        const CameraId cameraId = rs.Views().AllocateCamera("MaskCoverageWriters.Camera");
        CameraData camera{};
        camera.view = Matrix4x4::Identity();
        camera.proj = Matrix4x4::Identity();
        camera.viewProj = Matrix4x4::Identity();
        rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
        scene.View = rs.Views().AllocateView("MaskCoverageWriters.View", cameraId);
        rs.Views().SetViewRenderLayerMask(scene.View, RenderLayerMask::Default());
        rs.Views().SetViewWorldId(scene.View, kWorldId);
        // Alpha 0 marks a pixel that no colour draw wrote.
        ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearColorValue.a = 0.0f;
        clear.clearDepth = true;
        clear.clearDepthValue = 0.0f;
        rs.Views().SetViewTargets(scene.View, 0, 0, 0, clear);

        scene.Meshes.reserve(4);
        MaterialDocument frontCard = SurfaceDocument("FrontCard", MaterialAlphaMode::Mask, {1.0f, 0.1f, 0.1f, 1.0f});
        MaterialDocument backCard = SurfaceDocument("BackCard", MaterialAlphaMode::Mask, {1.0f, 1.0f, 0.1f, 1.0f});
        if (spec.FrontCardModifier != CardModifier::None)
            frontCard.vertexModifier = ModifierFile(spec.FrontCardModifier);
        if (spec.BackCardModifier != CardModifier::None)
            backCard.vertexModifier = ModifierFile(spec.BackCardModifier);
        scene.FrontCardMeshKey = {GUID::Generate(), 0};
        const auto [front, frontHandle] =
            AddSurface(scene, frontCard, MakeCardMesh("FrontCard", kFrontCardDepth, 0u), scene.FrontCardMeshKey, true);
        ASSERT_NE(front, nullptr);
        ASSERT_EQ(HasKeyword(front->GetVariantKey().materialKeywords, MaterialKeyword::HasVertexMod),
                  spec.FrontCardModifier != CardModifier::None);
        scene.FrontCard = front;
        scene.FrontCardDocument = frontCard;
        scene.FrontCardMesh = frontHandle;
        if (spec.TwoCards)
            ASSERT_NE(AddSurface(scene, backCard, MakeCardMesh("BackCard", kBackCardDepth, 1u), {GUID::Generate(), 0},
                                 true)
                          .first,
                      nullptr);
        if (spec.Wall)
            ASSERT_NE(AddSurface(scene, SurfaceDocument("Wall", MaterialAlphaMode::Opaque, {0.1f, 1.0f, 0.1f, 1.0f}),
                                 MakeQuadMesh("Wall", -1.0f, 1.0f, kWallDepth), {GUID::Generate(), 0}, true)
                          .first,
                      nullptr);
        if (WriterIsQuad(spec.Writer))
        {
            const bool entity = !WriterKeepsDepthWritable(spec.Writer);
            const auto [writer, writerHandle] =
                AddSurface(scene, SurfaceDocument("Writer", MaterialAlphaMode::Opaque, {0.1f, 0.1f, 1.0f, 1.0f}),
                           MakeQuadMesh("Writer", -1.0f, 0.0f, WriterDepth(spec.Writer)), {GUID::Generate(), 0}, entity);
            ASSERT_NE(writer, nullptr);
            scene.WriterConstants.Extra.x = std::bit_cast<float>(writer->GetGpuSceneMaterialIndex());
            scene.Writer.Material = writer;
            scene.Writer.Geometry.Mesh = writerHandle;
            scene.Writer.Bindings.PushConstants = std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(&scene.WriterConstants), sizeof(ForwardDrawConstants));
        }
        if (spec.SecondView)
        {
            scene.SecondView = rs.Views().AllocateView("MaskCoverageWriters.SecondView", cameraId);
            rs.Views().SetViewRenderLayerMask(scene.SecondView, RenderLayerMask::Default());
            rs.Views().SetViewWorldId(scene.SecondView, kWorldId);
            rs.Views().SetViewTargets(scene.SecondView, 0, 0, 0, clear);
            const size_t firstViewSubmissions = scene.Submissions.size();
            for (size_t submission = 0; submission < firstViewSubmissions; ++submission)
            {
                WorldSubmissionRecord record = scene.Submissions[submission];
                record.viewId = scene.SecondView;
                scene.Submissions.push_back(record);
            }
        }
        ASSERT_EQ(front->GetAlphaMode(), MaterialAlphaMode::Mask);
    }

    // The view's set of heads that test Equal (PrepassTestedHeadSet), as its last world pass declare left it.
    static std::span<const uint64_t> TestedHeads(Scene& scene, ViewId view)
    {
        const ViewRegistry::PerViewResources* perView = scene.Services.Views().FindPerView(view);
        if (!perView)
            return {};
        return PrepassTestedHeadSetTestAccess::Heads(perView->PrepassTestedHeads);
    }

    // The id (MaskHeadId) of the front card's batch in `view`; nullopt when the view has no such batch.
    static std::optional<uint64_t> FrontCardHead(Scene& scene, ViewId view)
    {
        for (const WorldDrawBuilder::BatchKey& key : scene.Services.GetEntityBatchKeys(view))
            if (key.material == scene.FrontCard)
                return MaskHeadId(key.materialIndex, key.meshIndex);
        return std::nullopt;
    }

    // The targets of one view's world pass. The graph keeps the name pointers: pass string literals.
    static RenderServices::WorldPassTargetsRG ImportTargets(RenderGraph::RGFrame& frame, uint32_t samples,
                                                            const char* depthName, const char* colourName,
                                                            const char* resolveName)
    {
        const uint32_t readable = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferSrc);
        RenderServices::WorldPassTargetsRG targets{};
        targets.Depth = frame.ImportPersistentTexture(
            depthName,
            TargetDesc(TextureFormat::D32_FLOAT, static_cast<uint32_t>(TextureUsage::DepthStencil) | readable,
                       samples));
        targets.Color = frame.ImportPersistentTexture(
            colourName,
            TargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget) | readable,
                       samples));
        if (samples > 1u)
            targets.Resolve = frame.ImportPersistentTexture(
                resolveName,
                TargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget) | readable,
                           1u));
        return targets;
    }

    // The device pipeline-cache lookups (hits and misses) made on this thread so far.
    uint64_t PipelineLookups() const
    {
        const PipelineCacheStats stats = m_Device->GetPipelineCacheStats();
        return stats.Hits + stats.Misses;
    }

    // Draws one device frame. With `withPrepass`, the camera prepass writes the depth first. `profiling` receives
    // the profiling of the frame whose device slot this frame begins again (RGFrame::ResolveProfiling). A non-null
    // `worldDeclareRequests` receives the heap requests of the world pass declares on this thread, and a non-null
    // `worldDeclareLookups` their device pipeline-cache lookups. The second view (SceneSpec::SecondView) draws first;
    // `colour` is the first view's.
    void DrawFrame(const SceneSpec& spec, Scene& scene, RenderGraph::RGFrame& frame, uint64_t frameIndex,
                   bool withPrepass, std::vector<uint8_t>& colour, RenderGraph::RGFrame::RGProfilingSnapshot& profiling,
                   std::string& worldPassName, uint64_t* worldDeclareRequests = nullptr,
                   uint64_t* worldDeclareLookups = nullptr)
    {
        RenderServices& rs = scene.Services;
        ASSERT_TRUE(m_Device->BeginFrame());
        frame.BeginFrame(frameIndex);
        profiling = frame.LastFrameProfiling();
        rs.BeginWorldDrawFrame();
        rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(scene.Submissions));
        rs.BuildWorldBatchKeys();
        rs.Materials().FinalizeFrameBuffers();
        if (rs.GetGPUScene()->IsDirty())
            rs.GetGPUScene()->FlushGPUBuffers();
        SubmitASunBehindTheCamera(rs, scene.View);
        if (spec.SecondView)
            rs.WriteViewLightBuffer(scene.SecondView);
        if (spec.Writer == DepthWriter::EmptyColourPass)
            rs.EmitForwardCommand(scene.View, DrawCommand{}, ForwardDrawDepth::ColourPass);
        else if (WriterKeepsDepthWritable(spec.Writer))
            rs.EmitForwardCommand(scene.View, scene.Writer, ForwardDrawDepth::ColourPass);

        const RenderServices::WorldPassTargetsRG targets =
            withPrepass ? ImportTargets(frame, spec.Samples, "MaskCoverageWriters.PrepassDepth",
                                        "MaskCoverageWriters.PrepassColour", "MaskCoverageWriters.PrepassResolve")
                        : ImportTargets(frame, spec.Samples, "MaskCoverageWriters.ColourDepth",
                                        "MaskCoverageWriters.ColourColour", "MaskCoverageWriters.ColourResolve");
        const RenderServices::WorldPassTargetsRG secondTargets =
            spec.SecondView ? ImportTargets(frame, spec.Samples, "MaskCoverageWriters.SecondViewDepth",
                                            "MaskCoverageWriters.SecondViewColour",
                                            "MaskCoverageWriters.SecondViewResolve")
                            : RenderServices::WorldPassTargetsRG{};

        rs.ScheduleGpuSkinningAndRetarget(frame);
        rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        rs.ScheduleWorldBucketerDispatches(frame);
        if (withPrepass)
        {
            ASSERT_TRUE(rs.AddWorldDepthPrepassForView(frame, scene.View, targets.Depth, 0.0f).IsValid());
            if (spec.SecondView)
                ASSERT_TRUE(
                    rs.AddWorldDepthPrepassForView(frame, scene.SecondView, secondTargets.Depth, 0.0f).IsValid());
        }
        std::optional<Memory::AllocationCountScope> declare;
        if (worldDeclareRequests)
            declare.emplace(Memory::CountWindow::ThisThread);
        const uint64_t lookupsBefore = PipelineLookups();
        RenderServices::WorldPassRG second{};
        if (spec.SecondView)
            second = rs.AddWorldPassForView(frame, scene.SecondView, secondTargets, spec.WorldPassKeywords);
        const auto world = rs.AddWorldPassForView(frame, scene.View, targets, spec.WorldPassKeywords);
        if (worldDeclareLookups)
            *worldDeclareLookups = PipelineLookups() - lookupsBefore;
        if (worldDeclareRequests)
            *worldDeclareRequests = declare->Count();
        declare.reset();
        ASSERT_TRUE(world.Pass.IsValid());
        if (spec.SecondView)
        {
            ASSERT_TRUE(second.Pass.IsValid());
            frame.MarkOutput(second.EffectiveColor);
        }
        worldPassName = frame.Graph().PassName(world.Pass.Id);
        frame.MarkOutput(world.EffectiveColor);
        const auto ticket = RequestTextureReadbackRG(m_Device.get(), frame, world.EffectiveColor,
                                                     "MaskCoverageWriters.Colour");
        ASSERT_TRUE(ticket);
        frame.Execute();
        OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
        m_Device->WaitForIdle();
        ViewReadbackResult result{};
        ASSERT_TRUE(ticket->TryGet(result)) << "the colour readback did not resolve";
        ASSERT_EQ(result.pixels.size(), static_cast<size_t>(kTargetSize) * kTargetSize * 4u);
        colour = std::move(result.pixels);
        m_Device->Present();
    }

    // Enqueues the front card's Equal colour variant with the key the world pass's head asks for with `winding`. A
    // key that the frames asked for is published already; another one is not until the compile publishes.
    static void EnqueueFrontCardEqualVariant(Scene& scene, const SceneSpec& spec, ReliefDepthSource source,
                                             uint32_t samples, FrontFace winding,
                                             PipelineVariantCache::InstancedVariantKey& key)
    {
        RenderServices& rs = scene.Services;
        const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(scene.FrontCardMesh);
        ASSERT_NE(entry, nullptr);
        MeshGPUEntryBindings bindings{};
        ASSERT_TRUE(rs.GetMeshGPURegistry().TryGetDrawableBindings(*entry, bindings));
        const Material& card = *scene.FrontCard;
        key = rs.Materials().Variants().EnqueueColorVariantCompileForTesting(
            card, BoundStreamVertexFlags(*entry, bindings, card.IgnoresVertexColor()), entry->topology,
            WorldEntityColorKeywords(spec.WorldPassKeywords, card.GetVariantKey().materialKeywords,
                                     card.GetAlphaMode(), source),
            samples, winding, ColorDepthTest::EqualToPrepass);
    }

    // Builds the front card's Equal colour pipeline for `winding`, as a head asks for it in a frame with the prepass
    // beside a depth-writing forward draw.
    static void BuildFrontCardEqualPipeline(Scene& scene, const SceneSpec& spec, FrontFace winding)
    {
        RenderServices& rs = scene.Services;
        PipelineVariantCache& variants = rs.Materials().Variants();
        const PipelineFormatKey formats = rs.Views().GetViewWorldColorFormatKey(scene.View);
        PipelineVariantCache::InstancedVariantKey key{};
        ASSERT_NO_FATAL_FAILURE(EnqueueFrontCardEqualVariant(scene, spec, ReliefDepthSource::PrepassUnreadable,
                                                             formats.RasterizationSamples, winding, key));
        variants.SubmitPendingVariantCompiles();
        variants.ApplyPendingVariantPublishes();
        ASSERT_TRUE(variants.HasColorVariantForTesting(key));
        const GraphicsPipelineId pipeline = variants.SnapshotColorVariantForTesting(key).CurrentPipelineId;
        ASSERT_TRUE(variants.EnsureConcreteWarm(*scene.FrontCard, pipeline, formats))
            << "the Equal colour pipeline did not build";
    }

    bool BuildsInFlight(const Scene& scene) const
    {
        for (const Material* material : scene.Materials)
            if (scene.Services.Materials().Variants().HasPipelineBuildsInFlight(*material))
                return true;
        return false;
    }

    // Draws frames until no build is in flight and two frames read back the same; `colour` receives the last one.
    void DrawUntilSettled(const SceneSpec& spec, Scene& scene, RenderGraph::RGFrame& frame, uint64_t& frameIndex,
                          bool withPrepass, std::vector<uint8_t>& colour)
    {
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        const uint64_t firstFrame = frameIndex;
        colour.clear();
        bool stable = false;
        for (; frameIndex < firstFrame + kMaxFrames && !stable; ++frameIndex)
        {
            std::vector<uint8_t> next;
            ASSERT_NO_FATAL_FAILURE(
                DrawFrame(spec, scene, frame, frameIndex, withPrepass, next, profiling, worldPassName));
            stable = frameIndex + 1 >= firstFrame + kMinFrames && !BuildsInFlight(scene) && next == colour;
            colour = std::move(next);
        }
        ASSERT_TRUE(stable) << "the scene did not settle in " << kMaxFrames << " frames";
    }

    // Draws frames (with the prepass unless the spec turns it off) until the scene settles, then frames with pipeline
    // statistics until the colour pass's counters resolve.
    void DrawSettled(const SceneSpec& spec, SettledFrame& settled)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        uint64_t frameIndex = 0;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, spec.Prepass, settled.Colour));
        settled.Source = rs.Views().GetViewWorldReliefDepthSource(scene.View);

        frame.SetProfilingEnabled(true);
        frame.SetPipelineStatisticsEnabled(true);
        // The counters of a frame resolve at a later frame's begin; every settled frame draws the same.
        for (int resolveFrame = 0; frame.PipelineStatisticsSupported() && resolveFrame < kMaxResolveFrames &&
                                   !settled.InstanceFragments;
             ++resolveFrame)
        {
            std::vector<uint8_t> colour;
            ASSERT_NO_FATAL_FAILURE(DrawFrame(spec, scene, frame, frameIndex++, spec.Prepass, colour, profiling, worldPassName));
            settled.InstanceFragments = MeasuredScopeFragments(profiling, worldPassName + ".Instances");
        }
        settled.StatisticsSupported = frame.PipelineStatisticsSupported();

        // The front card's Equal colour variant, as the world pass's head asks for it. A key that the frames never
        // asked for is enqueued here and is not published yet.
        PipelineVariantCache& variants = rs.Materials().Variants();
        PipelineVariantCache::InstancedVariantKey key{};
        ASSERT_NO_FATAL_FAILURE(
            EnqueueFrontCardEqualVariant(scene, spec, settled.Source, spec.Samples, rs.GetFrontFace(), key));
        settled.EqualPublished = variants.HasColorVariantForTesting(key);
        if (settled.EqualPublished)
        {
            const GraphicsPipelineDesc* desc =
                m_Device->LookupGraphicsPipeline(variants.SnapshotColorVariantForTesting(key).CurrentPipelineId);
            settled.EqualTestsEqualAndWritesNone = desc && desc->DepthStencil.depthTestEnable &&
                                                   desc->DepthStencil.depthCompareOp == CompareOp::Equal &&
                                                   !desc->DepthStencil.depthWriteEnable;
        }
        variants.SubmitPendingVariantCompiles();
        variants.ApplyPendingVariantPublishes();

        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // Draws colour-only frames until the front card draws, builds its Equal pipeline, then holds every pipeline
    // build and draws frames with the prepass: the prepass cannot draw the card's head. Counts the pixels that the
    // colour-only frame drew and a held frame did not.
    void DrawWithThePrepassHeadHeld(const SceneSpec& spec, uint32_t& covered, uint32_t& missing)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        std::vector<uint8_t> colourOnly;
        uint64_t frameIndex = 0;
        const auto drawnAt = [](const std::vector<uint8_t>& colour, size_t pixel)
        { return colour[pixel * 4u + 3u] != 0u; };
        for (; frameIndex < kMaxFrames; ++frameIndex)
        {
            ASSERT_NO_FATAL_FAILURE(
                DrawFrame(spec, scene, frame, frameIndex, false, colourOnly, profiling, worldPassName));
            if (frameIndex + 1 >= kMinFrames && !BuildsInFlight(scene) && DrawnPixels(colourOnly) > 0u)
                break;
        }
        ASSERT_LT(frameIndex, static_cast<uint64_t>(kMaxFrames)) << "the colour-only frame did not draw the card";

        // The Equal colour pipeline the head would test the prepass's coverage with, built before the hold.
        ASSERT_NO_FATAL_FAILURE(BuildFrontCardEqualPipeline(scene, spec, rs.GetFrontFace()));

        Testing::HeldPipelineBuilds held(*m_Device);
        constexpr int kHeldFrames = 3;
        for (int heldFrame = 0; heldFrame < kHeldFrames; ++heldFrame, ++frameIndex)
        {
            std::vector<uint8_t> withPrepass;
            ASSERT_NO_FATAL_FAILURE(
                DrawFrame(spec, scene, frame, frameIndex, true, withPrepass, profiling, worldPassName));
            for (size_t pixel = 0; pixel * 4u < colourOnly.size(); ++pixel)
                missing += drawnAt(colourOnly, pixel) && !drawnAt(withPrepass, pixel) ? 1u : 0u;
        }
        for (size_t pixel = 0; pixel * 4u < colourOnly.size(); ++pixel)
            covered += drawnAt(colourOnly, pixel) ? 1u : 0u;
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // Warms the front card's head with the prepass, adds a mirrored instance, settles colour-only frames and builds
    // the flipped Equal pipeline. Then draws prepass frames with every build held, so the prepass cannot draw the
    // mirrored head, and counts the pixels that the colour-only frame drew and a held frame did not.
    void DrawAMirroredCardWhileItsFlippedPrepassHeadBuilds(const SceneSpec& spec, uint32_t& covered,
                                                           uint32_t& missing)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        std::vector<uint8_t> baseOnly;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, true, baseOnly));
        ASSERT_NO_FATAL_FAILURE(AddMirroredFrontCard(scene));
        std::vector<uint8_t> colourOnly;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, false, colourOnly));
        ASSERT_GT(DrawnPixels(colourOnly), DrawnPixels(baseOnly)) << "the mirrored card did not draw";
        ASSERT_NO_FATAL_FAILURE(BuildFrontCardEqualPipeline(scene, spec, FlipWinding(rs.GetFrontFace())));

        Testing::HeldPipelineBuilds held(*m_Device);
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        constexpr int kHeldFrames = 3;
        for (int heldFrame = 0; heldFrame < kHeldFrames; ++heldFrame, ++frameIndex)
        {
            std::vector<uint8_t> withPrepass;
            ASSERT_NO_FATAL_FAILURE(
                DrawFrame(spec, scene, frame, frameIndex, true, withPrepass, profiling, worldPassName));
            for (size_t pixel = 0; pixel * 4u < colourOnly.size(); ++pixel)
                missing += colourOnly[pixel * 4u + 3u] != 0u && withPrepass[pixel * 4u + 3u] == 0u ? 1u : 0u;
        }
        covered = DrawnPixels(colourOnly);
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // Draws `steps` frames after the scene settles. Before each one the clock advances by a longer step, in exact
    // binary steps, so the frames of two scenes read the same clock.
    void DrawClockSteps(const SceneSpec& spec, int steps, std::vector<std::vector<uint8_t>>& frames)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        std::vector<uint8_t> settled;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, spec.Prepass, settled));
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        for (int step = 0; step < steps; ++step)
        {
            for (int tick = 0; tick <= step; ++tick)
            {
                ::GameEngine::Time::Detail::SetFrameDeltaTime(0.25f);
                ::GameEngine::Time::Detail::AdvanceAnimationClock(1.0);
            }
            std::vector<uint8_t> colour;
            ASSERT_NO_FATAL_FAILURE(
                DrawFrame(spec, scene, frame, frameIndex++, spec.Prepass, colour, profiling, worldPassName));
            frames.push_back(std::move(colour));
        }
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // The heap requests and the device pipeline-cache lookups of the world pass declares, one for each slot of
    // `requests` and `lookups`, in frames after the scene settles. `sources` receives the depth source of the view and
    // of the second view (SceneSpec::SecondView).
    void CountWarmWorldPassDeclares(const SceneSpec& spec, std::vector<uint64_t>& requests,
                                    std::vector<uint64_t>& lookups, std::array<ReliefDepthSource, 2>& sources)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        std::vector<uint8_t> colour;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, spec.Prepass, colour));
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        lookups.resize(requests.size());
        for (size_t repeat = 0; repeat < requests.size(); ++repeat)
            ASSERT_NO_FATAL_FAILURE(DrawFrame(spec, scene, frame, frameIndex++, spec.Prepass, colour, profiling,
                                              worldPassName, &requests[repeat], &lookups[repeat]));
        sources[0] = rs.Views().GetViewWorldReliefDepthSource(scene.View);
        if (spec.SecondView)
            sources[1] = rs.Views().GetViewWorldReliefDepthSource(scene.SecondView);
        if (spec.Prepass)
        {
            const std::optional<uint64_t> head = FrontCardHead(scene, scene.View);
            ASSERT_TRUE(head.has_value());
            const std::span<const uint64_t> heads = TestedHeads(scene, scene.View);
            EXPECT_TRUE(std::binary_search(heads.begin(), heads.end(), *head)) << "the front card's head tests Equal";
            if (spec.SecondView)
            {
                const std::span<const uint64_t> secondHeads = TestedHeads(scene, scene.SecondView);
                EXPECT_TRUE(std::binary_search(secondHeads.begin(), secondHeads.end(), *head))
                    << "the second view's front card head tests Equal";
            }
        }
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // Whether the view's set of heads that test Equal holds the front card's head.
    static bool FrontCardTestsEqual(Scene& scene, ViewId view)
    {
        const std::optional<uint64_t> head = FrontCardHead(scene, view);
        const std::span<const uint64_t> heads = TestedHeads(scene, view);
        return head && std::binary_search(heads.begin(), heads.end(), *head);
    }

    // Whether the front card's prepass head is built for the prepass depth. Asks the device only: the probe moves no
    // readiness epoch.
    bool FrontCardPrepassHeadWarm(Scene& scene, const SceneSpec& spec)
    {
        RenderServices& rs = scene.Services;
        const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(scene.FrontCardMesh);
        MeshGPUEntryBindings bindings{};
        if (!entry || !rs.GetMeshGPURegistry().TryGetDrawableBindings(*entry, bindings))
            return false;
        const EntityDepthHead head = ChooseEntityDepthHead(*scene.FrontCard, *entry, bindings, DepthPassType::Prepass,
                                                           kEntityDepthPassKeywords, /*cpuDrawStream=*/false);
        const PipelineVariantCache::VariantServeUnit* unit = rs.Materials().Variants().FindOrRequestPrepassVariant(
            *scene.FrontCard, head.DrawVertexFlags, entry->topology, head.Choice.Keywords, rs.GetFrontFace());
        const std::optional<PipelineFormatKey> formats = CameraPrepassFormatKey(TextureFormat::D32_FLOAT, spec.Samples);
        return unit && formats && m_Device->TryGetWarmGraphicsPipeline(unit->PipelineId, *formats).IsValid();
    }

    // Draws colour-only frames until the front card draws, then holds every pipeline build and draws prepass frames:
    // the front card's prepass head cannot build. Then runs the held builds before each prepass frame until the view's
    // set holds the head. `heldTestsEqual` receives whether a held frame's set held it, `framesAfterWarm` the frames
    // drawn after the head was built until the set held it (nullopt: never in kMaxFrames).
    void DrawUntilAHeldPrepassHeadTurnsWarm(const SceneSpec& spec, bool& heldTestsEqual,
                                            std::optional<int>& framesAfterWarm)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        std::vector<uint8_t> colour;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, false, colour));
        ASSERT_GT(DrawnPixels(colour), 0u) << "the colour-only frame did not draw the card";

        Testing::HeldPipelineBuilds held(*m_Device);
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        constexpr int kHeldFrames = 3;
        for (int heldFrame = 0; heldFrame < kHeldFrames; ++heldFrame)
        {
            ASSERT_NO_FATAL_FAILURE(
                DrawFrame(spec, scene, frame, frameIndex++, true, colour, profiling, worldPassName));
            heldTestsEqual = heldTestsEqual || FrontCardTestsEqual(scene, scene.View);
        }
        ASSERT_FALSE(FrontCardPrepassHeadWarm(scene, spec)) << "the hold did not keep the prepass head cold";

        std::optional<int> warmSince;
        for (int attempt = 0; attempt < kMaxFrames && !framesAfterWarm; ++attempt)
        {
            held.RunAll();
            ASSERT_NO_FATAL_FAILURE(
                DrawFrame(spec, scene, frame, frameIndex++, true, colour, profiling, worldPassName));
            if (warmSince)
                ++*warmSince;
            if (FrontCardTestsEqual(scene, scene.View))
                framesAfterWarm = warmSince.value_or(0);
            else if (!warmSince && FrontCardPrepassHeadWarm(scene, spec))
                warmSince = 0;
        }
        held.RunAll();
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // Settles the scene with the prepass, then registers the front card's document again as Opaque and draws one
    // frame, then as Mask and draws until the scene settles. Receives whether the view's set held the front card's
    // head after each step.
    void DrawTheFrontCardOpaqueAndMaskAgain(const SceneSpec& spec, std::array<bool, 3>& testsEqual)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        std::vector<uint8_t> colour;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, true, colour));
        testsEqual[0] = FrontCardTestsEqual(scene, scene.View);

        MaterialDocument opaque = scene.FrontCardDocument;
        opaque.alphaMode = MaterialAlphaMode::Opaque;
        ASSERT_EQ(rs.Materials().RegisterMaterialFromDocument(scene.FrontCard->GetGuid(), opaque), scene.FrontCard);
        ASSERT_EQ(scene.FrontCard->GetAlphaMode(), MaterialAlphaMode::Opaque);
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        ASSERT_NO_FATAL_FAILURE(DrawFrame(spec, scene, frame, frameIndex++, true, colour, profiling, worldPassName));
        testsEqual[1] = FrontCardTestsEqual(scene, scene.View);

        ASSERT_EQ(rs.Materials().RegisterMaterialFromDocument(scene.FrontCard->GetGuid(), scene.FrontCardDocument),
                  scene.FrontCard);
        ASSERT_EQ(scene.FrontCard->GetAlphaMode(), MaterialAlphaMode::Mask);
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, true, colour));
        testsEqual[2] = FrontCardTestsEqual(scene, scene.View);
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // Draws prepass frames: `frames` frames, or until the scene settles when `untilSettled`. `staleFrames` counts the
    // frames whose set held the front card's head while its prepass head was not built, `coldFrames` the frames that
    // head was not built.
    void DrawCountingStaleFrames(const SceneSpec& spec, Scene& scene, RenderGraph::RGFrame& frame, uint64_t& frameIndex,
                                 int frames, bool untilSettled, int& staleFrames, int& coldFrames)
    {
        RenderGraph::RGFrame::RGProfilingSnapshot profiling{};
        std::string worldPassName;
        std::vector<uint8_t> colour;
        bool stable = false;
        for (int attempt = 0; attempt < frames && !stable; ++attempt)
        {
            std::vector<uint8_t> next;
            ASSERT_NO_FATAL_FAILURE(DrawFrame(spec, scene, frame, frameIndex++, true, next, profiling, worldPassName));
            // A head built after this frame's declare reads cold here only if it was cold at the declare too.
            const bool cold = !FrontCardPrepassHeadWarm(scene, spec);
            coldFrames += cold ? 1 : 0;
            staleFrames += cold && FrontCardTestsEqual(scene, scene.View) ? 1 : 0;
            stable = untilSettled && attempt + 1 >= kMinFrames && !BuildsInFlight(scene) && next == colour;
            colour = std::move(next);
        }
        if (untilSettled)
            ASSERT_TRUE(stable) << "the scene did not settle in " << frames << " frames";
    }

    // Settles the scene with the prepass, recompiles the front card's pipeline as a shader edit does, and draws until
    // the scene settles again. Counts the frames as DrawCountingStaleFrames does, for the new shader generation.
    void DrawAfterTheFrontCardRecompiles(const SceneSpec& spec, int& staleFrames, int& coldFrames,
                                         bool& testsEqualAfter)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        std::vector<uint8_t> colour;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, true, colour));
        ASSERT_TRUE(FrontCardTestsEqual(scene, scene.View)) << "the settled Mask card";

        rs.Materials().RecompileMaterialPipeline(scene.FrontCard->GetGuid(), scene.FrontCardDocument);
        ASSERT_NO_FATAL_FAILURE(
            DrawCountingStaleFrames(spec, scene, frame, frameIndex, kMaxFrames, true, staleFrames, coldFrames));
        testsEqualAfter = FrontCardTestsEqual(scene, scene.View);
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // Settles the scene with the prepass at `spec`'s sample count, holds every pipeline build and draws 3 frames at
    // `samples` samples, then runs the held builds and draws until the scene settles. Counts the held frames and the
    // frames after the hold apart, as DrawCountingStaleFrames does, for the prepass head of the new format.
    void DrawAfterTheViewChangesItsSampleCount(const SceneSpec& spec, uint32_t samples, int& heldStaleFrames,
                                               int& heldColdFrames, int& settledStaleFrames, bool& testsEqualAfter)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        std::vector<uint8_t> colour;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, true, colour));
        ASSERT_TRUE(FrontCardTestsEqual(scene, scene.View)) << "the settled Mask card";

        SceneSpec changed = spec;
        changed.Samples = samples;
        {
            Testing::HeldPipelineBuilds held(*m_Device);
            constexpr int kHeldFrames = 3;
            ASSERT_NO_FATAL_FAILURE(DrawCountingStaleFrames(changed, scene, frame, frameIndex, kHeldFrames, false,
                                                            heldStaleFrames, heldColdFrames));
            held.RunAll();
        }
        int settledColdFrames = 0;
        ASSERT_NO_FATAL_FAILURE(DrawCountingStaleFrames(changed, scene, frame, frameIndex, kMaxFrames, true,
                                                        settledStaleFrames, settledColdFrames));
        testsEqualAfter = FrontCardTestsEqual(scene, scene.View);
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    // Settles the scene with the prepass, registers the front card's mesh again in place without its colour stream
    // (same key, handle and GPU row), and draws until the scene settles. The new mesh needs another prepass head.
    // Counts the frames as DrawCountingStaleFrames does; `sameHead` receives whether the batch key stayed the same.
    void DrawAfterTheFrontCardMeshIsRegisteredAgainWithoutColours(const SceneSpec& spec, int& staleFrames,
                                                                  int& coldFrames, bool& sameHead,
                                                                  bool& testsEqualAfter)
    {
        Scene scene;
        ASSERT_NO_FATAL_FAILURE(BuildScene(spec, scene));
        RenderServices& rs = scene.Services;
        FramePools pools(m_Device.get());
        RenderGraph::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        uint64_t frameIndex = 0;
        std::vector<uint8_t> colour;
        ASSERT_NO_FATAL_FAILURE(DrawUntilSettled(spec, scene, frame, frameIndex, true, colour));
        ASSERT_TRUE(FrontCardTestsEqual(scene, scene.View)) << "the settled Mask card";
        const std::optional<uint64_t> headBefore = FrontCardHead(scene, scene.View);

        Mesh rebuilt = MakeCardMesh("FrontCard", kFrontCardDepth, 0u);
        rebuilt.Color0.clear();
        ASSERT_TRUE(rs.GetMeshGPURegistry().RegisterSubmesh(scene.FrontCardMeshKey, rebuilt) == scene.FrontCardMesh)
            << "the registration must keep the handle";
        ASSERT_NO_FATAL_FAILURE(
            DrawCountingStaleFrames(spec, scene, frame, frameIndex, kMaxFrames, true, staleFrames, coldFrames));
        sameHead = FrontCardHead(scene, scene.View) == headBefore;
        testsEqualAfter = FrontCardTestsEqual(scene, scene.View);
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scene.CacheRoot, ec);
    }

    std::unique_ptr<IDevice> m_Device;
    std::filesystem::path m_ShaderDir;
};

// With a forward draw that writes its own depth in the view, the colour pass attaches the depth writable, and the
// cutout head still draws with its Equal variant: depth test Equal, no depth write.
TEST_F(MaskCoverageBesideDepthWriters, ACutoutHeadTestsEqualAndWritesNoDepthWhileAForwardDrawWritesDepth)
{
    SettledFrame settled{};
    ASSERT_NO_FATAL_FAILURE(DrawSettled({.Writer = DepthWriter::EmptyColourPass}, settled));
    ASSERT_EQ(settled.Source, ReliefDepthSource::PrepassUnreadable)
        << "the forward draw must keep the depth writable for this case";
    EXPECT_TRUE(settled.EqualPublished) << "the head never asked for its Equal colour variant";
    EXPECT_TRUE(settled.EqualTestsEqualAndWritesNone) << "the head's Equal variant must test Equal and write no depth";
}

// The colour pass's entity draws of two stacked cutout cards over a wall run the fragment shader once for each
// kept texel, with a depth-writing forward draw in the view as without one. A change that keeps the forward draw
// out of the prepass (grass without a prepass head) must not bring back the runs of the cut-away texels.
TEST_F(MaskCoverageBesideDepthWriters, StackedCutoutCardsRunTheirFragmentsOnlyForKeptTexelsBesideAColourPassDraw)
{
    SettledFrame readOnly{};
    ASSERT_NO_FATAL_FAILURE(DrawSettled({.Writer = DepthWriter::None}, readOnly));
    if (!readOnly.StatisticsSupported)
        GTEST_SKIP() << "no pipeline-statistics queries on this device";
    ASSERT_TRUE(readOnly.InstanceFragments.has_value()) << "the colour pass's counters never resolved";
    ASSERT_GE(*readOnly.InstanceFragments, static_cast<uint64_t>(kTargetSize) * kTargetSize)
        << "the counters read fewer runs than the pixels the wall and the cards cover";
    SettledFrame writable{};
    ASSERT_NO_FATAL_FAILURE(DrawSettled({.Writer = DepthWriter::EmptyColourPass}, writable));
    ASSERT_EQ(readOnly.Source, ReliefDepthSource::PrepassReadable);
    ASSERT_EQ(writable.Source, ReliefDepthSource::PrepassUnreadable);
    ASSERT_TRUE(writable.InstanceFragments.has_value());
    ::testing::Test::RecordProperty("readOnlyFragments", std::to_string(*readOnly.InstanceFragments));
    ::testing::Test::RecordProperty("writableFragments", std::to_string(*writable.InstanceFragments));
    EXPECT_LE(*readOnly.InstanceFragments, static_cast<uint64_t>(kTargetSize) * kTargetSize * 11u / 10u)
        << "with a read-only depth the cards and the wall shade about one fragment per pixel";
    EXPECT_EQ(*writable.InstanceFragments, *readOnly.InstanceFragments)
        << "the cut-away texels ran the fragment shader beside the depth-writing forward draw";
    EXPECT_EQ(DifferingPixels(writable.Colour, readOnly.Colour), 0u);
}

// A lit frame with a depth-writing forward quad nearer than the cards, or between the back card and the wall, equals
// the frame whose prepass writes the quad's depth (a read-only depth) and the frame without a prepass. Flat and bent
// cards, at one sample and at four.
TEST_F(MaskCoverageBesideDepthWriters, AFrameWithADepthWritingForwardDrawEqualsTheFramesWithAReadOnlyDepthAndNoPrepass)
{
    struct Case
    {
        DepthWriter Writable;
        DepthWriter ReadOnly;
        uint32_t Samples;
    };
    for (const CardModifier modifier : {CardModifier::None, CardModifier::Bend})
        for (const Case c : {Case{DepthWriter::NearColourPass, DepthWriter::NearEntity, 1u},
                             Case{DepthWriter::BetweenColourPass, DepthWriter::BetweenEntity, 1u},
                             Case{DepthWriter::NearColourPass, DepthWriter::NearEntity, 4u},
                             Case{DepthWriter::BetweenColourPass, DepthWriter::BetweenEntity, 4u}})
        {
            SCOPED_TRACE(::testing::Message() << (modifier == CardModifier::Bend ? "bent" : "flat") << " cards, writer "
                                              << static_cast<int>(c.Writable) << ", " << c.Samples << " samples");
            // The forward quad draws through the push constants: the world pass is declared without Instanced.
            const SceneSpec writableSpec{.Writer = c.Writable,
                                         .Samples = c.Samples,
                                         .FrontCardModifier = modifier,
                                         .BackCardModifier = modifier,
                                         .WorldPassKeywords = MaterialKeyword::IBL};
            SettledFrame writable{};
            ASSERT_NO_FATAL_FAILURE(DrawSettled(writableSpec, writable));
            SceneSpec readOnlySpec = writableSpec;
            readOnlySpec.Writer = c.ReadOnly;
            SettledFrame readOnly{};
            ASSERT_NO_FATAL_FAILURE(DrawSettled(readOnlySpec, readOnly));
            SceneSpec withoutPrepassSpec = writableSpec;
            withoutPrepassSpec.Prepass = false;
            SettledFrame withoutPrepass{};
            ASSERT_NO_FATAL_FAILURE(DrawSettled(withoutPrepassSpec, withoutPrepass));
            ASSERT_EQ(writable.Source, ReliefDepthSource::PrepassUnreadable);
            ASSERT_NE(readOnly.Source, ReliefDepthSource::PrepassUnreadable);
            ASSERT_EQ(withoutPrepass.Source, ReliefDepthSource::NoPrepass);
            EXPECT_EQ(DrawnPixels(writable.Colour), kTargetSize * kTargetSize)
                << "the wall covers the target: every pixel draws";
            EXPECT_GE(DistinctColours(writable.Colour), 4u)
                << "the frame must show the wall, the writer and both cards, each in its own colour";
            EXPECT_GT(WriterPixels(writable.Colour), 0u) << "the depth-writing forward draw must show at its place";
            EXPECT_EQ(DifferingPixels(writable.Colour, readOnly.Colour), 0u) << "against the read-only depth";
            EXPECT_EQ(DifferingPixels(writable.Colour, withoutPrepass.Colour), 0u) << "against no prepass";
        }
}

// While the prepass cannot draw a cutout head (its pipeline is still building), the colour pass keeps the
// material's nearer-or-equal test for that head beside a depth-writing forward draw, and draws every pixel of it.
TEST_F(MaskCoverageBesideDepthWriters, ACutoutHeadWhosePrepassPipelineIsBuildingDrawsBesideADepthWritingForwardDraw)
{
    uint32_t covered = 0;
    uint32_t missing = 0;
    ASSERT_NO_FATAL_FAILURE(DrawWithThePrepassHeadHeld(
        {.Writer = DepthWriter::EmptyColourPass, .TwoCards = false, .Wall = false}, covered, missing));
    EXPECT_GE(covered, kTargetSize * kTargetSize / 4u) << "the colour-only frame did not draw the card";
    EXPECT_EQ(missing, 0u) << missing << " pixels the colour pass did not draw while the prepass head was building";
}

// A mirrored instance of a cutout card draws with the flipped winding, whose prepass head is another pipeline. While
// that pipeline builds, the prepass skips the mirrored instance, and the colour pass keeps the material's
// nearer-or-equal test for it beside a depth-writing forward draw: every pixel of it draws.
TEST_F(MaskCoverageBesideDepthWriters, AMirroredCutoutInstanceDrawsWhileItsFlippedPrepassHeadIsBuilding)
{
    uint32_t covered = 0;
    uint32_t missing = 0;
    ASSERT_NO_FATAL_FAILURE(DrawAMirroredCardWhileItsFlippedPrepassHeadBuilds(
        {.Writer = DepthWriter::EmptyColourPass, .TwoCards = false, .Wall = false}, covered, missing));
    EXPECT_GE(covered, kTargetSize * kTargetSize / 2u) << "the two instances must cover the card's whole area";
    EXPECT_EQ(missing, 0u) << missing
                           << " pixels the colour pass did not draw while the flipped prepass head was building";
}

// A cutout card that the deformation clock sways: at each clock step the frame with the prepass and a depth-writing
// forward draw (an Equal head) equals the frame without a prepass, at one sample and at four. Both passes read the
// same clock, so the Equal test passes on each kept texel while the card moves.
TEST_F(MaskCoverageBesideDepthWriters, ACardThatTheClockSwaysDrawsTheSamePixelsWithAndWithoutThePrepass)
{
    constexpr int kSteps = 6;
    for (const uint32_t samples : {1u, 4u})
        for (const DepthWriter writer : {DepthWriter::EmptyColourPass, DepthWriter::BetweenColourPass})
        {
            SCOPED_TRACE(::testing::Message() << samples << " samples, writer " << static_cast<int>(writer));
            std::vector<std::vector<uint8_t>> arms[2];
            for (int arm = 0; arm < 2; ++arm)
                ASSERT_NO_FATAL_FAILURE(DrawClockSteps({.Writer = writer,
                                                        .Samples = samples,
                                                        .TwoCards = false,
                                                        .Wall = false,
                                                        .FrontCardModifier = CardModifier::Sway,
                                                        .Prepass = arm == 0,
                                                        .WorldPassKeywords = MaterialKeyword::IBL},
                                                       kSteps, arms[arm]));
            ASSERT_EQ(arms[0].size(), static_cast<size_t>(kSteps));
            ASSERT_EQ(arms[1].size(), static_cast<size_t>(kSteps));
            uint32_t moved = 0;
            for (int step = 0; step < kSteps; ++step)
            {
                EXPECT_EQ(DifferingPixels(arms[0][step], arms[1][step]), 0u) << "step " << step;
                if (step > 0)
                    moved += DifferingPixels(arms[1][step], arms[1][step - 1]);
            }
            EXPECT_GT(moved, 0u) << "the sway did not move the card between steps";
        }
}

// A warm world pass declare requests no heap memory and looks up no pipeline for a settled scene of cutout cards:
// with the prepass beside a depth-writing forward draw (the heads test Equal), with the prepass and a read-only depth,
// and without a prepass. The view keeps the heads that test Equal from the frame that decided them.
TEST_F(MaskCoverageBesideDepthWriters, AWarmWorldPassDeclareWithCutoutHeadsRequestsNoMemoryAndLooksUpNoPipeline)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    struct Arm
    {
        const char* Name;
        SceneSpec Spec;
        ReliefDepthSource Source;
    };
    const std::array<Arm, 3> arms{
        Arm{"writable", {.Writer = DepthWriter::EmptyColourPass}, ReliefDepthSource::PrepassUnreadable},
        Arm{"readOnly", {.Writer = DepthWriter::None}, ReliefDepthSource::PrepassReadable},
        Arm{"noPrepass", {.Writer = DepthWriter::EmptyColourPass, .Prepass = false}, ReliefDepthSource::NoPrepass}};
    for (const Arm& arm : arms)
    {
        SCOPED_TRACE(arm.Name);
        std::vector<uint64_t> requests(3u);
        std::vector<uint64_t> lookups;
        std::array<ReliefDepthSource, 2> sources{};
        ASSERT_NO_FATAL_FAILURE(CountWarmWorldPassDeclares(arm.Spec, requests, lookups, sources));
        ASSERT_EQ(sources[0], arm.Source);
        for (size_t repeat = 0; repeat < requests.size(); ++repeat)
        {
            const std::string name = std::string(arm.Name) + "Declare" + std::to_string(repeat);
            ::testing::Test::RecordProperty(name, std::to_string(requests[repeat]));
            ::testing::Test::RecordProperty(name + "Lookups", std::to_string(lookups[repeat]));
            EXPECT_EQ(requests[repeat], 0u) << "warm declare " << repeat;
            EXPECT_EQ(lookups[repeat], 0u) << "warm declare " << repeat;
        }
    }
}

// Two views of the same cutout cards in one frame: one beside a depth-writing forward draw, one with a read-only
// depth. Each view keeps its own decision, so the warm declares of both look up no pipeline and request no memory.
TEST_F(MaskCoverageBesideDepthWriters, TwoViewsWithDifferentDepthSourcesKeepTheirOwnCutoutHeadDecisions)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    std::vector<uint64_t> requests(3u);
    std::vector<uint64_t> lookups;
    std::array<ReliefDepthSource, 2> sources{};
    ASSERT_NO_FATAL_FAILURE(CountWarmWorldPassDeclares({.Writer = DepthWriter::EmptyColourPass, .SecondView = true},
                                                       requests, lookups, sources));
    ASSERT_EQ(sources[0], ReliefDepthSource::PrepassUnreadable);
    ASSERT_EQ(sources[1], ReliefDepthSource::PrepassReadable);
    for (size_t repeat = 0; repeat < requests.size(); ++repeat)
    {
        ::testing::Test::RecordProperty("declares" + std::to_string(repeat), std::to_string(requests[repeat]));
        ::testing::Test::RecordProperty("lookups" + std::to_string(repeat), std::to_string(lookups[repeat]));
        EXPECT_EQ(requests[repeat], 0u) << "warm frame " << repeat;
        EXPECT_EQ(lookups[repeat], 0u) << "warm frame " << repeat;
    }
}

// A cutout card whose prepass head builds while the view draws keeps no Equal test until the head is built, and
// tests Equal from the frame after: the build's landing moves the readiness epoch that the view's decision reads.
TEST_F(MaskCoverageBesideDepthWriters, ACutoutHeadTestsEqualFromTheFrameAfterItsPrepassHeadIsBuilt)
{
    bool heldTestsEqual = false;
    std::optional<int> framesAfterWarm;
    ASSERT_NO_FATAL_FAILURE(
        DrawUntilAHeldPrepassHeadTurnsWarm({.Writer = DepthWriter::EmptyColourPass}, heldTestsEqual, framesAfterWarm));
    EXPECT_FALSE(heldTestsEqual) << "a head that the prepass cannot draw must not test Equal";
    ASSERT_TRUE(framesAfterWarm.has_value()) << "the head never tested Equal after its build";
    ::testing::Test::RecordProperty("framesAfterWarm", *framesAfterWarm);
    EXPECT_LE(*framesAfterWarm, 1);
}

// A cutout card registered again as Opaque leaves the view's Equal heads in the next frame, and returns when it is
// registered as Mask again: the registration moves the material definition epoch that the view's decision reads.
TEST_F(MaskCoverageBesideDepthWriters, ACardRegisteredOpaqueLeavesTheEqualHeadsAndReturnsAsMask)
{
    std::array<bool, 3> testsEqual{};
    ASSERT_NO_FATAL_FAILURE(DrawTheFrontCardOpaqueAndMaskAgain({.Writer = DepthWriter::EmptyColourPass}, testsEqual));
    EXPECT_TRUE(testsEqual[0]) << "the settled Mask card";
    EXPECT_FALSE(testsEqual[1]) << "the frame after the Opaque registration";
    EXPECT_TRUE(testsEqual[2]) << "the settled frame after the Mask registration";
}

// A cutout card whose shader recompiles (a shader edit, hot reload) tests Equal only while the prepass can draw its
// head of the new shader generation: the recompile moves the material definition epoch that the view's decision reads.
TEST_F(MaskCoverageBesideDepthWriters, ARecompiledCutoutCardTestsEqualOnlyWhileThePrepassDrawsItsNewHead)
{
    int staleFrames = 0;
    int coldFrames = 0;
    bool testsEqualAfter = false;
    ASSERT_NO_FATAL_FAILURE(DrawAfterTheFrontCardRecompiles({.Writer = DepthWriter::EmptyColourPass}, staleFrames,
                                                            coldFrames, testsEqualAfter));
    ::testing::Test::RecordProperty("coldFrames", coldFrames);
    ::testing::Test::RecordProperty("staleFrames", staleFrames);
    EXPECT_GT(coldFrames, 0) << "the recompile must leave the new prepass head unbuilt for a frame";
    EXPECT_EQ(staleFrames, 0) << "a head the prepass cannot draw must not test Equal";
    EXPECT_TRUE(testsEqualAfter) << "the settled frame after the recompile";
}

// A view whose sample count changes (the MSAA setting) keeps no Equal test for a cutout head while the prepass head
// of the new format is not built: the prepass formats are an input of the view's decision.
TEST_F(MaskCoverageBesideDepthWriters, AViewWhoseSampleCountChangesTestsNoHeadEqualWhileItsPrepassHeadIsCold)
{
    int heldStaleFrames = 0;
    int heldColdFrames = 0;
    int settledStaleFrames = 0;
    bool testsEqualAfter = false;
    ASSERT_NO_FATAL_FAILURE(DrawAfterTheViewChangesItsSampleCount({.Writer = DepthWriter::EmptyColourPass}, 4u,
                                                                  heldStaleFrames, heldColdFrames, settledStaleFrames,
                                                                  testsEqualAfter));
    ::testing::Test::RecordProperty("heldColdFrames", heldColdFrames);
    ::testing::Test::RecordProperty("heldStaleFrames", heldStaleFrames);
    ::testing::Test::RecordProperty("settledStaleFrames", settledStaleFrames);
    EXPECT_GT(heldColdFrames, 0) << "the hold must keep the prepass head of the new format unbuilt";
    EXPECT_EQ(heldStaleFrames, 0) << "a head the prepass cannot draw must not test Equal";
    EXPECT_EQ(settledStaleFrames, 0) << "a head the prepass cannot draw must not test Equal";
    EXPECT_TRUE(testsEqualAfter) << "the settled multisampled frame";
}

// A cutout card whose mesh is registered again in place without its colour stream keeps its batch key, and keeps no
// Equal test while the prepass head of the new mesh is not built: the mesh content revision is an input of the view's
// decision.
TEST_F(MaskCoverageBesideDepthWriters, ACardMeshRebuiltInPlaceTestsNoHeadEqualWhileItsNewPrepassHeadIsCold)
{
    int staleFrames = 0;
    int coldFrames = 0;
    bool sameHead = false;
    bool testsEqualAfter = false;
    ASSERT_NO_FATAL_FAILURE(DrawAfterTheFrontCardMeshIsRegisteredAgainWithoutColours(
        {.Writer = DepthWriter::EmptyColourPass}, staleFrames, coldFrames, sameHead, testsEqualAfter));
    ::testing::Test::RecordProperty("coldFrames", coldFrames);
    ::testing::Test::RecordProperty("staleFrames", staleFrames);
    EXPECT_TRUE(sameHead) << "the registration keeps the batch key";
    EXPECT_GT(coldFrames, 0) << "the registration must leave the new prepass head unbuilt for a frame";
    EXPECT_EQ(staleFrames, 0) << "a head the prepass cannot draw must not test Equal";
    EXPECT_TRUE(testsEqualAfter) << "the settled frame after the registration";
}

// A cutout card whose vertex modifier reads a buffer that no pass provides. The prepass's bind drops its head, and
// the colour pass's bind drops it too: both passes take their resource tables from the same view and frame. The
// frame with the prepass beside a depth-writing forward draw equals the frame without a prepass.
TEST_F(MaskCoverageBesideDepthWriters, ACutoutHeadThatThePrepassBindDropsIsDroppedByTheColourBindToo)
{
    SettledFrame withPrepass{};
    ASSERT_NO_FATAL_FAILURE(DrawSettled(
        {.Writer = DepthWriter::EmptyColourPass, .FrontCardModifier = CardModifier::UnprovidedBuffer}, withPrepass));
    SettledFrame withoutPrepass{};
    ASSERT_NO_FATAL_FAILURE(DrawSettled({.Writer = DepthWriter::EmptyColourPass,
                                         .FrontCardModifier = CardModifier::UnprovidedBuffer,
                                         .Prepass = false},
                                        withoutPrepass));
    SettledFrame provided{};
    ASSERT_NO_FATAL_FAILURE(DrawSettled({.Writer = DepthWriter::EmptyColourPass, .Prepass = false}, provided));
    ASSERT_EQ(withPrepass.Source, ReliefDepthSource::PrepassUnreadable);
    EXPECT_TRUE(withPrepass.EqualPublished)
        << "the Equal decision must take the head: its programs compile and its prepass pipeline builds";
    EXPECT_GT(FrontCardPixels(provided.Colour), 0u) << "a frame that draws the front card shows no pixel of its colour";
    EXPECT_EQ(FrontCardPixels(withoutPrepass.Colour), 0u) << "the colour pass's bind must drop the card";
    EXPECT_EQ(DrawnPixels(withPrepass.Colour), kTargetSize * kTargetSize) << "the wall covers the target";
    EXPECT_EQ(DifferingPixels(withPrepass.Colour, withoutPrepass.Colour), 0u);
}

} // namespace
