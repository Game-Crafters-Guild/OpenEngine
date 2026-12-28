// The fixture of the far form's device suites and the scene pieces that both of their files use: the lit quad's
// view, the far frame's setup and kept frames, and the crown's shadows.
#pragma once

#include "Assets/AssetDecodeGate.h"
#include "Assets/FarRepresentationCache.h"
#include "Assets/ModelAsset.h"
#include "Assets/RenderPipelineAsset.h"
#include "Assets/TextureCook.h"
#include "Assets/TextureCookWorkers.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/LODGroup.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/SceneViewHidden.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/FarRepresentation/FarCapturePass.h"
#include "Engine/Rendering/FarRepresentation/FarDrawGroups.h"
#include "Engine/Rendering/FarRepresentation/FarFormMaterial.h"
#include "Engine/Rendering/FarRepresentation/FarFormRenderFeature.h"
#include "Engine/Rendering/FarRepresentation/FarFormTable.h"
#include "Engine/Rendering/FarRepresentation/FarFrameGrid.h"
#include "Engine/Rendering/FarRepresentation/FarMatchCapture.h"
#include "Engine/Rendering/FarRepresentation/FarMatchCheck.h"
#include "Engine/Rendering/FarRepresentation/FarMatchMeasures.h"
#include "Engine/Rendering/Systems/InstanceRowOverrides.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationBaker.h"
#include "Engine/Rendering/FrameOrchestrator.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/Pipeline/PipelineFrameResources.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneDrawWarm.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/TextureService.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Engine/Rendering/Systems/WorldInstanceRow.h"
#include "Image/Encode.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector4.h"
#include "Memory/StatsSnapshot.h"
#include "Noise/InterleavedGradientNoise.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "EngineLogCapture.h"
#include "ScopedPipelineFrame.h"
#include "ShadowMapRenderFeatureTestAccess.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"
#include "TestTempDir.h"
#include "TreeLevel.h"
#include "TreeTextures.h"
#include "Types/Color.h"
#include "Types/ColorUtils.h"
#include "Types/Fnv1a.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace FarRepresentationGpuTesting
{
using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
namespace fs = std::filesystem;

// Enough time for the capture variant to compile on a worker, publish and build, every strip to draw and
// read back, and the finish job to end. A frame with nothing else in it takes far less than one compile,
// so the loop waits on time, not on a count of frames.
constexpr std::chrono::seconds kBakeBudget{60};
// The bake of a full far form and its match check: 16 strips, their resolve, the encode of two atlases, and the
// passes of the check with their scoring.
constexpr std::chrono::seconds kFullBakeBudget{600};

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 1u << 20) {}
};

inline Vertex CardVertex(float x, float y, float u, float v)
{
    Vertex vertex{};
    vertex.Position[0] = x;
    vertex.Position[1] = y;
    vertex.Normal[2] = -1.0f;
    vertex.TexCoords[0] = u;
    vertex.TexCoords[1] = v;
    return vertex;
}

// A 1 m card in the model's XY plane, facing -Z.
inline Mesh MakeCardMesh()
{
    Mesh mesh{};
    mesh.Name = "FarCard";
    mesh.Vertices = {CardVertex(-0.5f, -0.5f, 0.0f, 1.0f), CardVertex(0.5f, -0.5f, 1.0f, 1.0f),
                     CardVertex(0.5f, 0.5f, 1.0f, 0.0f), CardVertex(-0.5f, 0.5f, 0.0f, 0.0f)};
    mesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
    for (int axis = 0; axis < 3; ++axis)
    {
        mesh.MinBounds[axis] = axis < 2 ? -0.5f : 0.0f;
        mesh.MaxBounds[axis] = axis < 2 ? 0.5f : 0.0f;
    }
    return mesh;
}

inline MaterialDocument CardDocument(float alpha, bool doubleSided = true)
{
    MaterialDocument doc{};
    doc.materialName = "FarCardLeaves";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = MaterialAlphaMode::Mask;
    doc.doubleSided = doubleSided;
    doc.properties["baseColor"] = std::vector<float>{0.2f, 0.5f, 0.1f, alpha};
    doc.properties["opacity"] = alpha;
    return doc;
}

struct LitFarQuad;
struct FarFrameSetup;
struct FarFrames;
struct CrownShadows;
struct CanopySetting;
struct CanopyStates;
struct BenchForestTree;

class FarRepresentationGpu : public testing::Test
{
  protected:
    inline static fs::path s_Workspace;

    static void SetUpTestSuite()
    {
        s_Workspace = TestUtils::MakeUniqueTempDirectory("ge-far-gpu");
        fs::create_directories(s_Workspace / "Assets");
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = s_Workspace.string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
    }

    static void TearDownTestSuite()
    {
        EngineCore::GetInstance().Shutdown();
        std::error_code ec;
        fs::remove_all(s_Workspace, ec);
    }

    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No graphics device available";
        if (!IsTextureCookEncoderAvailable())
            GTEST_SKIP() << "no block encoder compiled in";
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        const fs::path shaderDir = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(fs::exists(shaderDir)) << "staged shader tree not found: " << shaderDir.string();
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = s_Workspace / ("Shaders-" + GUID::Generate().ToString());
        context.IncludeDirs = {shaderDir};
        m_Services->Materials().SetMaterialBuildContext(context);
        m_Model = GUID::Generate();
        ASSERT_TRUE(m_Services->GetMeshGPURegistry().RegisterSubmesh({m_Model, 0}, MakeCardMesh()).IsValid());
    }

    void TearDown() override
    {
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        m_Device.reset();
    }

    GUID RegisterCardMaterial(float alpha, bool doubleSided = true)
    {
        return RegisterMaterial(CardDocument(alpha, doubleSided));
    }

    GUID RegisterMaterial(const MaterialDocument& document)
    {
        const GUID guid = GUID::Generate();
        EXPECT_NE(m_Services->Materials().RegisterMaterialFromDocument(guid, document), nullptr);
        return guid;
    }

    // A registered 16 x 16 opaque TGA in the project.
    static GUID RegisterTexture()
    {
        const fs::path path = s_Workspace / "Assets" / (GUID::Generate().ToString() + ".tga");
        std::vector<uint8> bytes(18, 0);
        bytes[2] = 2;
        bytes[12] = 16;
        bytes[14] = 16;
        bytes[16] = 32;
        bytes[17] = 0x28;
        for (int texel = 0; texel < 16 * 16; ++texel)
            bytes.insert(bytes.end(), {uint8(60), uint8(140), uint8(40), uint8(255)});
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                    static_cast<std::streamsize>(bytes.size()));
        return EngineCore::GetInstance().GetAssetManager().GetRegistry().GetAssetGUID(path);
    }

    // A PNG texture in the project, registered with the asset registry.
    static GUID RegisterPngTexture(const std::vector<uint8>& png)
    {
        const fs::path path = s_Workspace / "Assets" / (GUID::Generate().ToString() + ".png");
        std::ofstream(path, std::ios::binary)
            .write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
        const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(path);
        return registered.IsOk() ? registered.Value() : GUID::Null();
    }

    // The coverage of map 0 at the center of frame (column, row), decoded from the file.
    static uint8 CoverageAtFrameCenter(const FarFormFile& file, uint32 column, uint32 row)
    {
        const uint32 side = file.Layout.FrameCount * file.Layout.FrameSize;
        std::vector<uint8> rgba;
        if (!DecodeBlockPayloadRGBA8(::GameEngine::TextureFormat::BC7, side, side, file.Maps.Map0[0].data(),
                                     file.Maps.Map0[0].size(), rgba))
            return 0;
        const uint32 x = column * file.Layout.FrameSize + file.Layout.FrameSize / 2u;
        const uint32 y = row * file.Layout.FrameSize + file.Layout.FrameSize / 2u;
        return rgba[(y * side + x) * 4u + 3u];
    }

    FarBakeRequest MakeRequest(const GUID& material, const fs::path& output,
                               const Mathematics::Matrix4x4& node = Mathematics::Matrix4x4::Identity()) const
    {
        FarBakeRequest request;
        request.Model = m_Model;
        request.Combination.Materials = {material};
        request.Parts = {FarBakePart{0u, material, node}};
        request.Layout.FrameCount = 4;
        request.Layout.FrameSize = 8;
        request.Layout.MipCount = FarFormMipCount(request.Layout.FrameSize);
        request.Layout.SphereCenter = Mathematics::Vector3(0.0f, 0.0f, 0.0f);
        request.Layout.SphereRadius = 0.75f;
        request.Key = {ComputeFarIdentityHash(m_Model, request.Combination), 1u, 2u,
                       ComputeFarConfigHash(request.Layout, 0u, 0u, kFarMatchLadder, FarLevelReference{})};
        request.Output = output;
        return request;
    }

    // Runs frames while `pending` holds and the budget lasts. `declare` adds each frame's passes; with
    // `bindTextures`, each frame first lands the asset loads and binds their textures.
    void RunFramesWhile(const std::function<bool()>& pending,
                        const std::function<void(RenderGraph::RGFrame&)>& declare, std::chrono::milliseconds budget,
                        bool bindTextures = true)
    {
        IDevice* device = m_Device.get();
        FramePools pools(device);
        RenderGraph::RGFrame frame(device, &pools.Persistent, &pools.Transient, &pools.Ring);
        const auto deadline = std::chrono::steady_clock::now() + budget;
        for (uint64_t index = 0; std::chrono::steady_clock::now() < deadline && pending(); ++index)
        {
            if (bindTextures)
            {
                EngineCore::GetInstance().GetAssetManager().Update();
                m_Services->Textures().FlushPendingUploads();
            }
            frame.BeginFrame(index);
            m_Services->BeginWorldDrawFrame();
            m_Services->GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(index));
            m_Services->Materials().FinalizeFrameBuffers();
            declare(frame);
            frame.Execute();
            OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
            device->WaitForIdle();
        }
    }

    // Runs frames until the far form of `material` reaches a state `done` accepts, or the budget ends;
    // returns the state it saw after each frame.
    std::vector<FarBakeState> RunFramesUntil(FarRepresentationBaker& baker, const GUID& material,
                                             const std::function<bool(FarBakeState)>& done,
                                             std::chrono::milliseconds budget = kBakeBudget, bool bindTextures = true)
    {
        std::vector<FarBakeState> states;
        const FarCombination combination{{material}};
        RunFramesWhile([&] { return !done(baker.GetState(m_Model, combination)); },
                       [&](RenderGraph::RGFrame& frame)
                       {
                           // Only DeclareFrame moves the state, so the frame's state is the one it leaves.
                           baker.DeclareFrame(frame);
                           states.push_back(baker.GetState(m_Model, combination));
                       },
                       budget, bindTextures);
        return states;
    }

    // Runs frames until the far form of `material` is baked or failed, or the budget ends.
    std::vector<FarBakeState> RunFrames(FarRepresentationBaker& baker, const GUID& material,
                                        std::chrono::milliseconds budget = kBakeBudget, bool bindTextures = true)
    {
        return RunFramesUntil(baker, material, IsSettled, budget, bindTextures);
    }

    static bool IsSettled(FarBakeState state)
    {
        return state == FarBakeState::Baked || state == FarBakeState::Failed || state == FarBakeState::None;
    }

    static std::vector<char> FileBytes(const fs::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    // A storage buffer holding `values`, in CPU-visible memory of the kind `memory` names.
    BufferHandle StorageBuffer(const std::vector<Mathematics::Vector4>& values, BufferMemoryUsage memory)
    {
        BufferDesc desc{};
        desc.size = values.size() * sizeof(Mathematics::Vector4);
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        desc.memoryUsage = memory;
        desc.debugName = "FarRepresentationGpu.OctahedralProbe";
        const BufferHandle buffer = m_Device->CreateBuffer(desc);
        if (void* mapped = buffer.IsValid() ? m_Device->MapBuffer(buffer) : nullptr)
        {
            std::memcpy(mapped, values.data(), desc.size);
            m_Device->UnmapBuffer(buffer);
        }
        return buffer;
    }

    // Runs <build>/Shaders/Tests/octahedral_normal_probe.comp.spv: the encode of each direction, then the
    // decode of each coordinate. Empty, with `failure` set, when the probe is not built or does not run.
    std::vector<Mathematics::Vector4> RunOctahedralProbe(const std::vector<Mathematics::Vector4>& directions,
                                                         const std::vector<Mathematics::Vector4>& coordinates,
                                                         std::string& failure)
    {
        const fs::path probe = TestPaths::StagedRoot() / "Shaders" / "Tests" / "octahedral_normal_probe.comp.spv";
        std::vector<uint8_t> shader = Utils::ReadFile(probe.string());
        if (shader.empty())
        {
            failure = "the probe is not built: " + probe.string();
            return {};
        }
        DescriptorSetLayoutDesc layout{};
        for (uint32_t binding = 0; binding < 3; ++binding)
        {
            DescriptorBinding entry{};
            entry.binding = binding;
            entry.type = DescriptorType::StorageBuffer;
            entry.count = 1;
            entry.shaderStages = kShaderStageCompute;
            layout.bindings.push_back(entry);
        }
        ComputePipelineDesc desc{};
        desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(shader));
        desc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
        desc.DebugName = "FarRepresentationGpu.OctahedralProbe";
        const PipelineHandle pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(desc));
        if (!pipeline.IsValid())
        {
            failure = "the probe's compute pipeline did not build";
            return {};
        }

        std::vector<Mathematics::Vector4> results(directions.size() + coordinates.size());
        const BufferHandle buffers[] = {StorageBuffer(directions, BufferMemoryUsage::Upload),
                                        StorageBuffer(coordinates, BufferMemoryUsage::Upload),
                                        StorageBuffer(results, BufferMemoryUsage::Readback)};
        const std::size_t counts[] = {directions.size(), coordinates.size(), results.size()};
        DescriptorSetDesc setDesc{};
        setDesc.layout = layout;
        const DescriptorSetHandle set = m_Device->CreateDescriptorSet(setDesc);
        for (uint32_t binding = 0; binding < 3; ++binding)
            m_Device->UpdateStorageBufferBinding(set, binding, buffers[binding], 0,
                                                 counts[binding] * sizeof(Mathematics::Vector4));

        constexpr uint32_t kGroupSize = 64; // the probe's local_size_x
        const uint32_t invocations = static_cast<uint32_t>(std::max(directions.size(), coordinates.size()));
        auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->SetPipeline(pipeline);
        commands->BindDescriptorSet(0, set, pipeline);
        commands->Dispatch((invocations + kGroupSize - 1) / kGroupSize, 1, 1);
        commands->End();
        m_Device->ExecuteCommandLists({commands.get()});
        m_Device->WaitForIdle();
        if (const void* mapped = m_Device->MapBuffer(buffers[2]))
        {
            std::memcpy(results.data(), mapped, results.size() * sizeof(Mathematics::Vector4));
            m_Device->UnmapBuffer(buffers[2]);
        }
        else
        {
            failure = "the probe's results did not map";
            results.clear();
        }
        m_Device->DestroyDescriptorSet(set);
        for (const BufferHandle buffer : buffers)
            m_Device->DestroyBuffer(buffer);
        return results;
    }

    // Executes a frame that the spine declared and hands its submission over as the frame driver does: to the render
    // features (the shadow receiver measurement lands there, so the cascade fit follows it), then to its readbacks.
    void SubmitDeclaredFrame(RenderGraph::RGFrame& frame)
    {
        frame.Execute();
        m_Services->Spine().OnFrameSubmittedRG(frame, frame.SubmissionToken());
        OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
    }

    void ScoreBenchTreeCard(std::optional<uint32> referenceLevel, const Vector<Mathematics::Vector3>& directions,
                            const std::string& imageStem, Vector<FarMatchScore>& scores);
    LitFarQuad RenderLitFarQuad();
    FarFrames RenderFarFrames(const FarFrameSetup& setup);
    void MeasureCrown(const FarFormFile& file, MeshGPUHandle crownMesh, const GUID& material,
                      const Mathematics::Vector3& eyeDirection, const CrownShadows& shadows, const std::string& label,
                      double (&meshLuminance)[4], double (&farLuminance)[4]);
    void BakeCrown(const GUID& material, const fs::path& output, float scale, FarFormFile& file,
                   MeshGPUHandle& crownMesh);
    void MeasureCanopyStates(const FarFormFile& file, MeshGPUHandle crownMesh, const GUID& material,
                             const Mathematics::Vector3& eyeDirection, const CanopySetting& setting,
                             const std::string& label, CanopyStates& states);
    FarBakeRequest RequestForShape(const Mesh& mesh, const fs::path& output);
    FarBakeRequest RequestForModel(const Mesh& mesh, const GUID& material, float sphereRadius,
                                   const fs::path& output);
    void BakeToTheEnd(FarRepresentationBaker& baker, const FarBakeRequest& request);
    void PrepareBenchForestTree(BenchForestTree& tree);
    void PrepareMatchCheck(FarBakeRequest& request, FarFormFile& file, GUID& card);

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    GUID m_Model;
};

// The bench tree of the render tests: the ForestBench generator's tree at seed 1000, with all four levels made
// here by the generator (BuildTreeLevel), and tree_v0's bark and dense leaf textures (ForestBenchContent.cpp).
// tree_v0 ships the same seed and the same four levels.
constexpr uint64 kBenchTreeSeed = 1000;
constexpr uint64 kBenchBarkTextureSeed = 3;
constexpr uint64 kBenchLeafTextureSeed = 7;
constexpr float kBenchLeafCoverage = 0.60f;
constexpr float kBenchLeafCutoff = 0.5f;
constexpr float kBenchRoughness = 0.85f;

// A part of a bench tree level as the engine's importer places a GLB mesh: X mirrored.
inline Vector<Vertex> ImportedVertices(const ForestBench::BenchMesh& part)
{
    Vector<Vertex> vertices(part.Positions().size());
    for (std::size_t index = 0; index < vertices.size(); ++index)
    {
        vertices[index].Position[0] = -part.Positions()[index].x;
        vertices[index].Position[1] = part.Positions()[index].y;
        vertices[index].Position[2] = part.Positions()[index].z;
        vertices[index].Normal[0] = -part.Normals()[index].x;
        vertices[index].Normal[1] = part.Normals()[index].y;
        vertices[index].Normal[2] = part.Normals()[index].z;
        vertices[index].TexCoords[0] = part.Uvs()[index].x;
        vertices[index].TexCoords[1] = part.Uvs()[index].y;
    }
    return vertices;
}

// The indices of a part, the winding turned to match the mirror of ImportedVertices.
inline Vector<uint32> ImportedIndices(const ForestBench::BenchMesh& part)
{
    Vector<uint32> indices(part.Indices().begin(), part.Indices().end());
    for (std::size_t triangle = 0; triangle + 2 < indices.size(); triangle += 3)
        std::swap(indices[triangle + 1], indices[triangle + 2]);
    return indices;
}

inline Mathematics::Vector3 VertexPosition(const Vertex& vertex)
{
    return Mathematics::Vector3(vertex.Position[0], vertex.Position[1], vertex.Position[2]);
}

// The bark or the leaves of a bench tree with every generator level: level 0, and levels 1 to 3 as the
// authored chain, each with its own vertices.
inline Mesh BenchTreePartMesh(const std::vector<ForestBench::TreeLevel>& levels, bool leaves)
{
    Mesh mesh{};
    mesh.Name = leaves ? "Leaves" : "Bark";
    const ForestBench::BenchMesh& lod0 = leaves ? levels[0].Leaves : levels[0].Bark;
    mesh.Vertices = ImportedVertices(lod0);
    mesh.Indices = ImportedIndices(lod0);
    for (std::size_t level = 1; level < levels.size(); ++level)
    {
        const ForestBench::BenchMesh& part = leaves ? levels[level].Leaves : levels[level].Bark;
        mesh.ExtraLODVertices.push_back(ImportedVertices(part));
        mesh.ExtraLODs.push_back(ImportedIndices(part));
    }
    mesh.AuthoredLODs = true;
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (const Vertex& vertex : mesh.Vertices)
        box.Expand(VertexPosition(vertex));
    mesh.MinBounds[0] = box.min.x;
    mesh.MinBounds[1] = box.min.y;
    mesh.MinBounds[2] = box.min.z;
    mesh.MaxBounds[0] = box.max.x;
    mesh.MaxBounds[1] = box.max.y;
    mesh.MaxBounds[2] = box.max.z;
    return mesh;
}

// The sphere of the far form as the editor's bake request fits it (FitSphere, FarRepresentationBakeService.cpp):
// the center of the box of the drawn LOD0 vertices and the largest distance from it.
inline void FitBenchSphere(const Vector<Mesh>& meshes, FarFormLayout& layout)
{
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (const Mesh& mesh : meshes)
    {
        const Mathematics::Matrix4x4 node = Mathematics::Matrix4x4::FromColumnMajor(mesh.SourceNodeTransform);
        for (const Vertex& vertex : mesh.Vertices)
            box.Expand(node.TransformPoint(VertexPosition(vertex)));
    }
    layout.SphereCenter = (box.min + box.max) * 0.5f;
    layout.SphereRadius = 0.0f;
    for (const Mesh& mesh : meshes)
    {
        const Mathematics::Matrix4x4 node = Mathematics::Matrix4x4::FromColumnMajor(mesh.SourceNodeTransform);
        for (const Vertex& vertex : mesh.Vertices)
            layout.SphereRadius =
                std::max(layout.SphereRadius, (node.TransformPoint(VertexPosition(vertex)) - layout.SphereCenter).Length());
    }
}

// A bench material (ForestBenchContent.cpp, TreeMaterialFile): opaque one-sided bark, or masked two-sided leaves.
inline MaterialDocument BenchMaterialDocument(const GUID& texture, bool leaves)
{
    MaterialDocument doc{};
    doc.materialName = leaves ? "Forest Leaves" : "Forest Bark";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = leaves ? MaterialAlphaMode::Mask : MaterialAlphaMode::Opaque;
    doc.doubleSided = leaves;
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};
    doc.properties["metallic"] = 0.0f;
    doc.properties["roughness"] = kBenchRoughness;
    if (leaves)
        doc.properties["alphaCutoff"] = kBenchLeafCutoff;
    doc.textures["albedoMap"] = texture.ToString();
    return doc;
}

// CPU twins of the far surface's key and threshold (impostor.glsl). The key's layout: the count of the hash's low bits
// that the 24-bit key drops, and the grid's swap, mirror and shift bits.
constexpr uint32 kFarTreeKeyDroppedBits = 8u;
constexpr uint32 kFarGridSwapBit = 1u;
constexpr uint32 kFarGridMirrorXBit = 2u;
constexpr uint32 kFarGridMirrorYBit = 4u;
constexpr uint32 kFarGridShiftXFirstBit = 3u;
constexpr uint32 kFarGridShiftYFirstBit = 11u;
constexpr uint32 kFarGridShiftMask = 255u;

// The key of a far tree at `place` in sector (0, 0, 0), as impostor.glsl's FarTreeKey makes it: 24 bits.
inline uint32 FarTreeKeyAt(const Mathematics::Vector3& place)
{
    uint32 key = Hashing::PcgHash32(0u);
    key = Hashing::PcgHash32(key ^ 0u);
    key = Hashing::PcgHash32(key ^ 0u);
    key = Hashing::PcgHash32(key ^ std::bit_cast<uint32>(place.x));
    key = Hashing::PcgHash32(key ^ std::bit_cast<uint32>(place.y));
    key = Hashing::PcgHash32(key ^ std::bit_cast<uint32>(place.z));
    return key >> kFarTreeKeyDroppedBits;
}

// The threshold at phase 0 of the far tree with `key` at pixel (x, y), before its wrap into [0, 1)
// (impostor.glsl's FarCoverageThreshold): the noise on the tree's turned, mirrored and moved grid, plus the key's
// fraction.
inline float FarTreeThresholdSum(uint32 x, uint32 y, uint32 key)
{
    float column = static_cast<float>(x);
    float row = static_cast<float>(y);
    if ((key & kFarGridSwapBit) != 0u)
        std::swap(column, row);
    if ((key & kFarGridMirrorXBit) != 0u)
        column = -column;
    if ((key & kFarGridMirrorYBit) != 0u)
        row = -row;
    column += static_cast<float>((key >> kFarGridShiftXFirstBit) & kFarGridShiftMask);
    row += static_cast<float>((key >> kFarGridShiftYFirstBit) & kFarGridShiftMask);
    return Noise::InterleavedGradientNoise(Mathematics::Vector2(column + 0.5f, row + 0.5f)) + Hashing::PcgHashUnit(key);
}

// The next value in [0, 1) of a fixed linear congruential sequence.
inline float NextDustUnit(uint32& state)
{
    state = state * 1664525u + 1013904223u;
    return static_cast<float>(state >> 8u) / static_cast<float>(1u << 24u);
}

// The lit quad's scene: the far form of FarPlacementWorld's placement, a sphere of radius 2 m about the root at
// (10, 0, 5), every frame covered, every stored depth half a radius behind the plane through the sphere's center.
// The eye looks along +Z from 22 m, where the sphere spans about 23 of 129 pixels, below its switch size of 91 px.
// The view side is odd, so the ray of the center pixel runs through the sphere's center.
constexpr float kLitQuadRadius = 2.0f;
constexpr float kLitQuadEyeDistance = 22.0f;
constexpr uint32 kLitQuadViewSide = 129u;
constexpr float kLitQuadTanHalfFov = 0.5f;
constexpr float kLitQuadNearPlane = 0.5f;
constexpr float kLitQuadFarPlane = 400.0f;
constexpr uint32 kLitQuadFrameSize = 16u;
constexpr uint8 kLitQuadStoredDepthByte = 191;
// The caster: a sphere of half the far form's radius on the sun ray through the stored point behind the center,
// 5 m toward the sun. The sun runs across the view, so the sun ray through the card point in front of the center
// passes 1.5 radii from the caster's center, outside it.
constexpr float kLitQuadCasterRadius = 1.0f;
constexpr float kLitQuadCasterDistance = 5.0f;
// The pixels read: the 3 x 3 window about the center pixel, and the same window 9 pixels higher, 1.6 m above the
// stored point, out of the caster's shadow.
constexpr uint32 kLitQuadWindowHalf = 1u;
constexpr uint32 kLitQuadRaisedWindowRows = 9u;
// The shadow factor view's red byte: at or below kLitQuadShadowedByte the pixel is in shadow, at or above
// kLitQuadLitByte it is lit.
constexpr double kLitQuadShadowedByte = 32.0;
constexpr double kLitQuadLitByte = 220.0;
// Frames to wait for the far form, the caster and their pipelines, then frames to draw once both show.
constexpr int kLitQuadFrameLimit = 600;
constexpr int kLitQuadSettleFrames = 3;
// The stored depth is an 8-bit channel over the sphere's diameter.
constexpr float kStoredDepthLevels = 255.0f;

inline Mathematics::Vector3 LitQuadSphereCenter()
{
    return Mathematics::Vector3(10.0f, 0.0f, 5.0f);
}

// The eye's distance to the stored point on the center pixel's ray: the stored depth runs over the sphere's
// diameter, front to back.
inline float LitQuadStoredPointDistance()
{
    const float storedDepth = static_cast<float>(kLitQuadStoredDepthByte) / kStoredDepthLevels;
    return kLitQuadEyeDistance + (2.0f * storedDepth - 1.0f) * kLitQuadRadius;
}

inline Mathematics::Vector3 LitQuadSunDirection()
{
    return Mathematics::Vector3(1.0f, -0.25f, 0.0f).Normalize();
}

// What the lit quad's last frame shows: the shadow factor over the two windows and the depth at the center pixel.
struct LitFarQuad
{
    bool Rendered = false;
    double CenterShadow = 0.0;
    double RaisedShadow = 0.0;
    float CenterDepth = 0.0f;
};

// The axes of a view that looks along `forward` (unit) with +Y up, left-handed as MakeLookAtLH builds them.
struct LitQuadViewAxes
{
    Mathematics::Vector3 Right;
    Mathematics::Vector3 Up;
    Mathematics::Vector3 Forward;
};

inline LitQuadViewAxes LitQuadViewAxesFor(const Mathematics::Vector3& forward)
{
    const Mathematics::Vector3 right = Mathematics::Vector3::Cross(Mathematics::Vector3(0.0f, 1.0f, 0.0f), forward);
    return {right.Normalize(), Mathematics::Vector3::Cross(forward, right.Normalize()), forward};
}

// The view's pixel (column, row) of `point` for an eye at `eye` that looks at the lit quad's sphere center; rows run
// top to bottom.
inline std::pair<uint32, uint32> LitQuadPixelOf(const Mathematics::Vector3& point, const Mathematics::Vector3& eye)
{
    const LitQuadViewAxes axes = LitQuadViewAxesFor((LitQuadSphereCenter() - eye).Normalize());
    const Mathematics::Vector3 relative = point - eye;
    const float x = Mathematics::Vector3::Dot(relative, axes.Right);
    const float y = Mathematics::Vector3::Dot(relative, axes.Up);
    const float z = Mathematics::Vector3::Dot(relative, axes.Forward);
    const float half = 0.5f * static_cast<float>(kLitQuadViewSide);
    const float column = half * (1.0f + x / (z * kLitQuadTanHalfFov));
    const float row = half * (1.0f - y / (z * kLitQuadTanHalfFov));
    return {static_cast<uint32>(column), static_cast<uint32>(row)};
}

// The mean red byte of the window of half side kLitQuadWindowHalf about pixel (column, row).
inline double LitQuadWindowMean(const ViewReadbackResult& color, uint32 column, uint32 row)
{
    double sum = 0.0;
    uint32 count = 0;
    for (uint32 y = row - kLitQuadWindowHalf; y <= row + kLitQuadWindowHalf; ++y)
        for (uint32 x = column - kLitQuadWindowHalf; x <= column + kLitQuadWindowHalf; ++x)
        {
            sum += color.pixels[(static_cast<std::size_t>(y) * color.width + x) * 4u];
            ++count;
        }
    return sum / count;
}

// The depth buffer value of a point at view distance `distance` on the lit quad's view: reverse-Z perspective,
// A + B / distance.
inline float LitQuadDepthOfDistance(float distance)
{
    const Mathematics::Matrix4x4 projection = Mathematics::MakePerspectiveLH_ZO_ReverseZ(
        2.0f * std::atan(kLitQuadTanHalfFov), 1.0f, kLitQuadNearPlane, kLitQuadFarPlane);
    return projection[2][2] + projection[3][2] / distance;
}

inline float LitQuadDepthAt(const ViewReadbackResult& depth, uint32 column, uint32 row)
{
    float value = 0.0f;
    std::memcpy(&value, depth.pixels.data() + (static_cast<std::size_t>(row) * depth.width + column) * sizeof(float),
                sizeof(float));
    return value;
}

// A shader that the build stages beside the test executable, by its name under the build directory; empty when the
// build holds none.
inline fs::path StagedShaderPath(const fs::path& relativePath)
{
    std::error_code error;
    const fs::path path = TestPaths::StagedRoot() / relativePath;
    return fs::exists(path, error) ? path : fs::path{};
}

inline std::vector<uint8_t> StagedShaderBytes(const char* name)
{
    const fs::path path = name != nullptr ? StagedShaderPath(name) : fs::path{};
    return path.empty() ? std::vector<uint8_t>{} : Utils::ReadFile(path.string());
}

// The frame's culling, scatter and cascade kernels load by name. EngineCore resolves engine shaders through the
// editor's asset mount, which this suite does not make, so for its scope the loads read the build's staged shaders,
// as EngineTestShaderSetup.cpp does for the suites without EngineCore.
class ScopedStagedShaderLoads
{
  public:
    ScopedStagedShaderLoads() : m_Loader(Utils::GetShaderFileLoader()), m_Resolver(Utils::GetShaderPathResolver())
    {
        Utils::SetShaderFileLoader(&StagedShaderBytes);
        Utils::SetShaderPathResolver(&StagedShaderPath);
    }
    ~ScopedStagedShaderLoads()
    {
        Utils::SetShaderFileLoader(m_Loader);
        Utils::SetShaderPathResolver(m_Resolver);
    }
    ScopedStagedShaderLoads(const ScopedStagedShaderLoads&) = delete;
    ScopedStagedShaderLoads& operator=(const ScopedStagedShaderLoads&) = delete;

  private:
    Utils::ShaderFileLoaderFunc m_Loader;
    Utils::ShaderPathResolverFunc m_Resolver;
};

// The views that draw `world`, as EmitSubmissions takes them.
inline std::vector<const Rendering::ViewDesc*> ViewsOfWorld(RenderServices& services, uint64 world)
{
    std::vector<const Rendering::ViewDesc*> views;
    for (const Rendering::ViewDesc& view : services.Views().GetViews())
        if (ViewDrawsWorld(view, world))
            views.push_back(&view);
    return views;
}

inline TextureDesc LitQuadTargetDesc(Rendering::TextureFormat format, TextureUsage attachment)
{
    TextureDesc desc{};
    desc.width = desc.height = kLitQuadViewSide;
    desc.depth = desc.mipLevels = desc.arrayLayers = desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(attachment | TextureUsage::ShaderResource | TextureUsage::TransferSrc);
    return desc;
}

// The pipeline of the lit quad: the cascades, the camera prepass and the world pass, with no post effect.
constexpr const char* kLitQuadPipeline = R"json({
  "schemaVersion": 2, "pipelineName": "FarLitQuad",
  "passes": [
    { "id": "ViewParams", "type": "ViewParamsUpload" },
    { "id": "CSM", "type": "ShadowMap", "buffer": "ShadowData" },
    { "id": "Prepass", "type": "DepthPrepass", "clearDepthValue": 0.0 },
    { "id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "Instanced", "Shadows", "IBL"] }
  ],
  "outputs": { "FinalColor": "View.Resolve" }
})json";

// The ShadowMap pass's shadow distance when its pipeline names none (ShadowMapNode).
constexpr float kFarFrameMaxShadowDistance = 100.0f;

// The phases of the far frame's TAA jitter sequence.
constexpr uint32 kFarFrameJitterPhases = 8u;

// A root of the far form beside the first: its offset from the first root, its turn about +Y in radians and its
// uniform scale.
struct FarFrameRoot
{
    Mathematics::Vector3 Offset;
    float Yaw = 0.0f;
    float Scale = 1.0f;
};

// The transform of `root`: the first root's place (LitQuadSphereCenter) moved by the root's offset.
inline Components::Transform FarFrameRootTransform(const FarFrameRoot& root)
{
    return Components::Transform::FromTRS(
        Mathematics::WorldPosition::FromVector3(LitQuadSphereCenter() + root.Offset),
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f), root.Yaw),
        Mathematics::Vector3(root.Scale, root.Scale, root.Scale));
}

// The far frame's scene: the far rows of a far form, a lit sphere and opaque shapes, under one sun.
struct FarFrameSetup
{
    // The far form's file; the lit quad's solid frames when empty.
    std::optional<FarFormFile> Baked;
    // The eye's distance to the first root's far sphere, and the unit direction from the sphere's center toward it.
    float EyeDistance = kLitQuadEyeDistance;
    Mathematics::Vector3 EyeDirection = Mathematics::Vector3(0.0f, 0.0f, -1.0f);
    // Further roots of the far form.
    Vector<FarFrameRoot> MoreRoots;
    // The point whose pixel (FarFrames::QuadPixel) must hold depth before a frame counts as shown; the first root's
    // place when empty.
    std::optional<Mathematics::Vector3> ShownPoint;
    // The uniform scale of the first root.
    float RootScale = 1.0f;
    bool DrawFarRows = true;
    // False: every part of the first root has Shadow Casting off, so its far row casts nothing either.
    bool PartsCast = true;
    bool Taa = true;
    // The color the view clears to.
    ColorLinear Background{0.0f, 0.0f, 0.0f, 1.0f};
    Mathematics::Vector3 SunDirection = LitQuadSunDirection();
    bool SunCastsShadows = true;
    float SunIntensity = 3.0f;
    // The water that takes a share of the sun's light; none when empty.
    std::optional<WaterLight> Water;
    // The distance at which the cascades end.
    float MaxShadowDistance = kFarFrameMaxShadowDistance;
    // The cascades' resolution in texels; 0 keeps DirectionalShadowProjectSettings::kDefaultResolution.
    uint32 ShadowResolution = 0u;
    // The lit sphere's center; by default on the sun ray through the stored point.
    std::optional<Mathematics::Vector3> CasterCenter;
    // Shapes drawn beside the sphere: a mesh (the sphere's when none) moved and scaled by its matrix, with a material
    // (an opaque one of its color when none). A shape that casts only draws in the cascades.
    struct Shape
    {
        Mathematics::Matrix4x4 Matrix = Mathematics::Matrix4x4::Identity();
        Mathematics::Vector4 Color{1.0f, 1.0f, 1.0f, 1.0f};
        MeshGPUHandle Mesh{};
        GUID Material = GUID::Null();
        float BoundRadius = kLitQuadCasterRadius;
        Components::ShadowCasting Casting = Components::ShadowCasting::On;
    };
    Vector<Shape> Shapes;
    // The coverage of the lit quad's solid frames, over 255.
    uint8 Coverage = 255u;
    // Quads drawn with the far form's material as shadow-casting rows at the first root moved by each offset, with no
    // far terms: each casts in every cascade, whatever the far decision.
    Vector<Mathematics::Vector3> FarQuadCasterOffsets;
    // The cascades redraw on every frame, and each kept frame keeps a hash of their texels.
    bool ReadsCascades = false;
    // Each kept frame records how many cascades the cascade cache rendered in it.
    bool CountsCascadeRenders = false;
    // The eye moves by this on every frame, from the first.
    Mathematics::Vector3 EyeStrafePerFrame{};
    // The project's level knobs for the run: the global bias in log2 steps and the shadow caster detail.
    float GlobalLodBias = 0.0f;
    float ShadowCasterDetail = 1.0f;
    // Frames drawn after the quad and the sphere first show, before the frames that are kept.
    uint32 SettleFrames = 3u;
    uint32 KeptFrames = 1u;
};

// The kept frames of a far frame run: each frame's output in linear RGBA and depth, the last frame's depth, the world's
// render content version after each kept frame, and, when the run reads them, each kept frame's cascades: the count of
// texels that a caster wrote and the count that changed.
struct FarFrames
{
    bool Rendered = false;
    Vector<Vector<Mathematics::Vector4>> Colors;
    Vector<Vector<float>> Depths;
    Vector<float> Depth;
    Vector<uint64> ContentVersions;
    Vector<uint64> CascadeTexelsWritten;
    // For each kept frame after the first: the cascade texels that differ from the kept frame before it.
    Vector<uint64> CascadeTexelsChanged;
    std::pair<uint32, uint32> QuadPixel{};
    std::pair<uint32, uint32> CasterPixel{};
    // The cascades' resolution and the side of a texel of the view's cascade 0 in metres, after the last frame.
    uint32 ShadowResolution = 0u;
    float Cascade0Texel = 0.0f;
    // After the last frame: the view's cascades, their view-depth splits, and the cascades that its fit narrows to the
    // measured receivers (bit i for cascade i).
    uint32 CascadeCount = 0u;
    float SplitDistances[kMaxShadowCascades]{};
    uint32 NarrowedCascades = 0u;
    // After the last frame, when the run reads the cascades: each cascade's light view-projection and the depths of
    // every cascade layer, layer after layer. The array has no initializer: GCC 16 refuses FarFrames{} with one.
    Mathematics::Matrix4x4 CascadeLightVP[kMaxShadowCascades];
    Vector<float> LastCascades;
    // For each kept frame: the cascades that the cascade cache evaluated and rendered, and a hash of the light
    // view-projections.
    Vector<uint64> CascadeEvaluations;
    Vector<uint64> CascadeRenders;
    Vector<uint64> LightMatrixHashes;

    Mathematics::Vector4 ColorAt(std::size_t frame, std::pair<uint32, uint32> pixel) const
    {
        return Colors[frame][static_cast<std::size_t>(pixel.second) * kLitQuadViewSide + pixel.first];
    }
    float DepthAt(std::pair<uint32, uint32> pixel) const
    {
        return Depth[static_cast<std::size_t>(pixel.second) * kLitQuadViewSide + pixel.first];
    }
    // True when a pixel of the window of half side kLitQuadWindowHalf about `pixel` holds depth.
    bool HoldsDepthNear(std::pair<uint32, uint32> pixel) const
    {
        for (uint32 y = pixel.second - kLitQuadWindowHalf; y <= pixel.second + kLitQuadWindowHalf; ++y)
            for (uint32 x = pixel.first - kLitQuadWindowHalf; x <= pixel.first + kLitQuadWindowHalf; ++x)
                if (DepthAt({x, y}) > 0.0f)
                    return true;
        return false;
    }
};

// The sun's shadows and the placement of a crown frame.
struct CrownShadows
{
    bool Casts = false;
    // Drawn in the cascades only under the far crown, as a far tree's parts are in a cascade whose texel is finer than
    // the far form's match (the far sphere's radius over the match radius in texels). Where the far form's card casts,
    // the far arm has none.
    MeshGPUHandle FarCaster{};
    // The far arm asserts that a cascade holds a caster at the crown's center: the far row's card drew there.
    bool ChecksCardCast = false;
    // The far arm draws the crown's mesh in the camera only, beside the far rows: the mesh receives the card's shadow.
    bool MeshUnderCard = false;
    // False: the far arm's parts cast nothing, so its far row casts nothing (FarFrameSetup::PartsCast).
    bool PartsCast = true;
    // The project's level knobs of both arms (FarFrameSetup).
    float GlobalLodBias = 0.0f;
    float ShadowCasterDetail = 1.0f;
    float MaxShadowDistance = kFarFrameMaxShadowDistance;
    // Texels of the cascades; 0 keeps the ShadowMap pass's own.
    uint32 CascadeResolution = 0u;
    // An opaque sphere this far from the crown's center toward the sun, drawn in the cascades only under both arms.
    float InnerCasterRadius = 0.0f;
    float InnerCasterDistance = 0.0f;
    // The uniform scale of the far row's root and of the mesh crown.
    float Scale = 1.0f;
    // The eye's distance and the lit sphere's offset from the crown, in multiples of the test crown's view: a crown of
    // that many times the test crown's world size fills the same pixels.
    float ViewScale = 1.0f;
    // Each far run asserts that its fit narrows to the measured receivers every cascade from 1 up that meets the
    // crown's view depths.
    bool ExpectNarrowed = false;
};

} // namespace FarRepresentationGpuTesting
