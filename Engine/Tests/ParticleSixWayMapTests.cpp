// The two light maps of a Particle Sheet hold data. The particle surface declares
// them `// @texture positiveAxesMap linear` and `negativeAxesMap linear`, so a map that a project
// imports with default settings samples UNORM: a light on each signed axis reads the stored value
// (128 reads 0.502), not its sRGB decode (0.216), whatever color space the texture asset has.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/TextureAsset.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/TexturePackageCook.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "EngineLogCapture.h"
#include "Image/Decode.h"
#include "Image/Encode.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"
#include "Particles/Rendering/ParticleMaterials.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

constexpr StringId kPositiveAxes = HashStringId("positiveAxesMap");
constexpr StringId kNegativeAxes = HashStringId("negativeAxesMap");

// Half a step of an 8-bit value: a byte read as data lands within it; its sRGB decode does not.
constexpr float kByteTolerance = 0.5f / 255.0f;
float AsData(uint8_t value) { return value / 255.0f; }

// The RGB bytes of a PNG file, top row first.
Image::Image8 DecodeRgb(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return Image::Decode8(bytes, path.string(), Image::DecodeChannels::Rgb);
}

// The response to a light on +X, +Y, +Z, -X, -Y and -Z, in that order.
using AxisResponses = std::array<float, 6>;

// The response of the default layout (SignedAxes) at one texel for a light on each signed axis,
// through the include the particle surface lights with. texelFetch decodes an sRGB view as a
// draw's sample does.
constexpr const char kResponseKernel[] = R"glsl(#version 450
#include "Includes/particle_six_way.glsl"
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) uniform sampler2D positiveAxes;
layout(set = 0, binding = 1) uniform sampler2D negativeAxes;
layout(set = 0, binding = 2, std430) buffer Output { float responses[6]; } result;
void main()
{
    vec3 positive = max(texelFetch(positiveAxes, TEXEL, 0).rgb, vec3(0.0));
    vec3 negative = max(texelFetch(negativeAxes, TEXEL, 0).rgb, vec3(0.0));
    for (int axis = 0; axis < 6; ++axis)
    {
        vec3 direction = vec3(0.0);
        direction[axis % 3] = axis < 3 ? 1.0 : -1.0;
        result.responses[axis] = GE_SixWayResponse(positive, negative, direction);
    }
}
)glsl";

// The engine over a scratch project, with its render services and the staged shader tree, as an
// editor that opens a project has them. Each test stops it, so no tag of one test reaches another.
class ParticleSixWayMaps : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_PreviousDirectory = fs::current_path();
        m_Workspace = TestUtils::MakeUniqueTempDirectory("ge-six-way");
        fs::create_directories(m_Workspace / "Assets");
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = m_Workspace.string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device));
        const fs::path shaderDir = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(fs::exists(shaderDir / "Surfaces" / "particle_surface.glsl"))
            << "staged shader tree not found: " << shaderDir.string();
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = m_Workspace / "Shaders";
        context.IncludeDirs = {shaderDir};
        m_Services->Materials().SetMaterialBuildContext(context);
    }

    // The device is shared by the executable's tests, so it stays up. The engine moves the
    // working directory into the workspace, which cannot be removed until it moves back.
    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        EngineCore::GetInstance().Shutdown();
        fs::current_path(m_PreviousDirectory);
        std::error_code error;
        fs::remove_all(m_Workspace, error);
    }

    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    // A 4 x 4 PNG of one RGB value in the project, imported with default settings: no metadata.
    fs::path WriteFlatMap(uint8_t r, uint8_t g, uint8_t b) const
    {
        constexpr uint32_t kSize = 4;
        std::vector<uint8_t> rgba;
        for (uint32_t texel = 0; texel < kSize * kSize; ++texel)
            rgba.insert(rgba.end(), {r, g, b, uint8_t(255)});
        const fs::path path = m_Workspace / "Assets" / (GUID::Generate().ToString() + ".png");
        EXPECT_TRUE(Image::WritePngFile(path, rgba, kSize, kSize));
        return path;
    }

    // A copy of a file of the staged six-way smoke sample in the project, imported with default settings.
    fs::path CopySampleTexture(const char* name) const
    {
        const fs::path source =
            TestPaths::StagedRoot() / "Engine" / "Tests" / "Fixtures" / "SixWaySmoke" / "Assets" / "Textures" / name;
        const fs::path target = m_Workspace / "Assets" / name;
        std::error_code error;
        EXPECT_TRUE(fs::copy_file(source, target, error)) << source.string() << ": " << error.message();
        return target;
    }

    static GUID Import(const fs::path& path)
    {
        const auto registered = Registry().RegisterAssetByPath(path);
        EXPECT_TRUE(registered.IsOk()) << path.string();
        return registered.IsOk() ? registered.Value() : GUID::Null();
    }

    static Components::ParticleRenderer LitRenderer()
    {
        Components::ParticleRenderer renderer;
        renderer.Lighting = Components::ParticleLightingMode::Lit;
        return renderer;
    }

    // A Particle Sheet with these two light maps in the default packing, and the color sheet when one is given.
    static Particles::ParticleSheet SignedAxesSheet(const GUID& positive, const GUID& negative,
                                                    const GUID& color = GUID::Null())
    {
        Particles::ParticleSheet sheet;
        sheet.LightMapA = positive;
        sheet.LightMapB = negative;
        sheet.Color = color;
        return sheet;
    }

    // A Particle Sheet in the project that names these two light maps, by GUID or by project path, in the default
    // packing.
    fs::path WriteSheet(const std::string& positive, const std::string& negative) const
    {
        const fs::path path = m_Workspace / "Assets" / (GUID::Generate().ToString() + ".particlesheet");
        std::ofstream(path, std::ios::binary)
            << R"({"source":"Imported","contrast":1,"imported":{"lightMapA":")" << positive
            << R"(","lightMapB":")" << negative
            << R"(","packing":"SignedAxes","columns":1,"rows":1,"frameCount":0}})";
        return path;
    }

    AssetManifestEntry ManifestEntry(const fs::path& path) const
    {
        const GUID guid = Registry().GetAssetGUID(path);
        AssetMetadata metadata;
        EXPECT_TRUE(Registry().TryGetAssetMetadata(guid, metadata)) << path.string();
        return {guid, metadata.Type, path, path.lexically_relative(m_Workspace), "project"};
    }

    // The color space that an export of the files `exported` stages for the texture at `path`, with the bindings
    // that the export reads from those files.
    std::string ExportedColorSpace(const fs::path& path, std::initializer_list<fs::path> exported) const
    {
        AssetManifest manifest;
        for (const fs::path& file : exported)
            manifest.entries.push_back(ManifestEntry(file));
        const FlatMap<GUID, PackagedTextureBinding> bindings =
            CollectPackagedTextureBindings(m_Workspace, manifest, EngineCore::GetInstance().GetAssetManager());
        const AssetManifestEntry entry = ManifestEntry(path);
        const PackagedTextureBinding* binding = bindings.Find(entry.guid);
        AssetDatabase::AssetRecord record;
        StageTextureImportMetadata(Registry(), entry, binding ? *binding : PackagedTextureBinding{}, record);
        const auto staged = record.kv.find(kTextureColorSpaceMetaKey);
        return staged == record.kv.end() ? std::string{} : staged->second;
    }

    // The material the particle renderer registers for a Lit renderer with a sheet of these two light maps,
    // in the default packing, once both maps and the optional color sheet are bound.
    Material* RegisterSixWayParticles(const GUID& positive, const GUID& negative, const GUID& sheet = GUID::Null())
    {
        const Particles::ParticleSheet particleSheet = SignedAxesSheet(positive, negative, sheet);
        const MaterialDocument doc =
            Particles::BuildParticleRenderMaterialDocument(LitRenderer(), &particleSheet, nullptr, {});
        const GUID guid = GUID::Generate();
        Material* material = m_Services->Materials().RegisterMaterialFromDocument(guid, doc);
        if (!material)
            return nullptr;
        TextureService& textures = m_Services->Textures();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!textures.IsMaterialTextureBindingComplete(guid) && std::chrono::steady_clock::now() < deadline)
        {
            EngineCore::GetInstance().GetAssetManager().Update();
            textures.FlushPendingUploads();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        textures.FlushPendingUploads();
        EXPECT_TRUE(textures.IsMaterialTextureBindingComplete(guid)) << "the six-way maps never bound";
        EXPECT_TRUE(material->GetTexture(kPositiveAxes).IsValid()) << "map A did not bind";
        EXPECT_TRUE(material->GetTexture(kNegativeAxes).IsValid()) << "map B did not bind";
        return material;
    }

    Rendering::TextureFormat BoundFormat(const Material& material, StringId slot) const
    {
        return m_Device->GetTextureFormat(material.GetTexture(slot));
    }

    // The six responses of the material's bound maps at `texel`, computed on the GPU.
    AxisResponses LitFromEachAxis(const Material& material, int texelX = 0, int texelY = 0)
    {
        AxisResponses responses{};
        const fs::path shaderDir = TestPaths::StagedRenderingShadersDir();
        ShaderProgramCompileRequest request{};
        request.debugName = "SixWayMapResponse";
        request.baseDirectory = shaderDir;
        request.includeDirs = {shaderDir};
        request.cacheRoot = m_Workspace / "ResponseKernel";
        ShaderStageCompileSpec stage{};
        stage.stage = "cs";
        stage.sourcePath = shaderDir / "SixWayMapResponse.comp";
        stage.inlineSource = std::string(kResponseKernel);
        stage.inlineSource.insert(stage.inlineSource.find('\n') + 1, "#define TEXEL ivec2(" + std::to_string(texelX) +
                                                                          ", " + std::to_string(texelY) + ")\n");
        request.stages.push_back(stage);
        ShaderProgramCompileResult compiled;
        std::string error;
        EXPECT_TRUE(ShaderCompileService::CompileProgramToCache(request, m_Device->PreferredShaderSource(), compiled,
                                                                &error))
            << error;
        if (!compiled.stageBytes.contains("cs"))
            return responses;

        DescriptorSetLayoutDesc layout;
        for (uint32_t binding = 0; binding < 3; ++binding)
        {
            DescriptorBinding entry;
            entry.binding = binding;
            entry.type = binding < 2 ? DescriptorType::CombinedImageSampler : DescriptorType::StorageBuffer;
            entry.count = 1;
            entry.shaderStages = kShaderStageCompute;
            layout.bindings.push_back(entry);
        }
        PipelineDesc pipelineDesc;
        pipelineDesc.type = PipelineType::Compute;
        pipelineDesc.computeShader = compiled.stageBytes.at("cs");
        pipelineDesc.descriptorSetLayouts.push_back(layout);
        const PipelineHandle pipeline = m_Device->CreatePipeline(pipelineDesc);
        const SamplerHandle sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearRepeat("SixWayMapResponse"));
        BufferDesc outputDesc;
        outputDesc.size = sizeof(responses);
        outputDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc);
        outputDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        const BufferHandle output = m_Device->CreateBuffer(outputDesc);
        const BufferHandle readback = m_Device->CreateReadbackBuffer(sizeof(responses), "SixWayMapResponse.Readback");
        DescriptorSetDesc setDesc;
        setDesc.layout = layout;
        setDesc.transient = false;
        const DescriptorSetHandle set = m_Device->CreateDescriptorSet(setDesc);
        EXPECT_TRUE(pipeline.IsValid() && sampler.IsValid() && output.IsValid() && readback.IsValid() && set.IsValid());
        if (pipeline.IsValid() && sampler.IsValid() && output.IsValid() && readback.IsValid() && set.IsValid())
        {
            m_Device->UpdateCombinedImageSamplerBinding(set, 0, material.GetTexture(kPositiveAxes), sampler);
            m_Device->UpdateCombinedImageSamplerBinding(set, 1, material.GetTexture(kNegativeAxes), sampler);
            m_Device->UpdateStorageBufferBinding(set, 2, output, 0, sizeof(responses));
            auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
            commands->Begin();
            commands->SetPipeline(pipeline);
            commands->BindDescriptorSet(0, set, pipeline);
            commands->Dispatch(1, 1, 1);
            commands->Barrier(
                ResourceBarrier::CreateBufferBarrier(output, ResourceState::UnorderedAccess, ResourceState::CopySource));
            commands->CopyBuffer(output, readback, sizeof(responses), 0, 0);
            commands->End();
            m_Device->ExecuteCommandLists({commands.get()});
            m_Device->WaitForIdle();
            if (const auto* values = static_cast<const float*>(m_Device->MapBuffer(readback)))
            {
                std::copy(values, values + responses.size(), responses.begin());
                m_Device->UnmapBuffer(readback);
            }
            else
            {
                ADD_FAILURE() << "the response readback did not map";
            }
        }
        if (set.IsValid())
            m_Device->DestroyDescriptorSet(set);
        if (readback.IsValid())
            m_Device->DestroyBuffer(readback);
        if (output.IsValid())
            m_Device->DestroyBuffer(output);
        if (sampler.IsValid())
            m_Device->DestroySampler(sampler);
        if (pipeline.IsValid())
            m_Device->DestroyPipeline(pipeline);
        return responses;
    }

    static void ExpectResponses(const AxisResponses& actual, const AxisResponses& expected)
    {
        constexpr const char* kAxes[] = {"+X", "+Y", "+Z", "-X", "-Y", "-Z"};
        for (size_t axis = 0; axis < actual.size(); ++axis)
            EXPECT_NEAR(actual[axis], expected[axis], kByteTolerance) << "light on " << kAxes[axis];
    }

    IDevice* m_Device = nullptr;
    std::unique_ptr<RenderServices> m_Services;
    fs::path m_Workspace;
    fs::path m_PreviousDirectory;
};
} // namespace

// A response of 128 in both maps at default import settings reads 128 / 255 from every signed axis.
TEST_F(ParticleSixWayMaps, AFlatMapAtDefaultImportReadsAsDataFromEverySignedAxis)
{
    const GUID map = Import(WriteFlatMap(128, 128, 128));
    Material* material = RegisterSixWayParticles(map, map);
    ASSERT_NE(material, nullptr);
    if (HasFailure())
        return;
    EXPECT_EQ(BoundFormat(*material, kPositiveAxes), Rendering::TextureFormat::RGBA8_UNORM);
    EXPECT_EQ(BoundFormat(*material, kNegativeAxes), Rendering::TextureFormat::RGBA8_UNORM);
    const float data = AsData(128);
    ExpectResponses(LitFromEachAxis(*material), {data, data, data, data, data, data});
}

// Map A holds +X, +Y and +Z in R, G and B, map B holds -X, -Y and -Z: a different value on each
// channel shows that each signed axis reads its own channel, as data.
TEST_F(ParticleSixWayMaps, EachSignedAxisReadsItsOwnChannelOfTheDefaultLayout)
{
    const GUID positive = Import(WriteFlatMap(40, 80, 120));
    const GUID negative = Import(WriteFlatMap(160, 200, 240));
    Material* material = RegisterSixWayParticles(positive, negative);
    ASSERT_NE(material, nullptr);
    if (HasFailure())
        return;
    ExpectResponses(LitFromEachAxis(*material),
                    {AsData(40), AsData(80), AsData(120), AsData(160), AsData(200), AsData(240)});
}

// The surface declares the texture sheet's slot without `linear`, so the sheet keeps its asset's
// color space and reads as color beside the two response maps.
TEST_F(ParticleSixWayMaps, TheTextureSheetStillReadsAsColor)
{
    const GUID map = Import(WriteFlatMap(128, 128, 128));
    const GUID sheet = Import(WriteFlatMap(200, 200, 200));
    Material* material = RegisterSixWayParticles(map, map, sheet);
    ASSERT_NE(material, nullptr);
    if (HasFailure())
        return;
    // The sheet's Color slot cooks BC7; with the texture cook off it uploads raw.
    const Rendering::TextureFormat format = BoundFormat(*material, HashStringId("albedoMap"));
    EXPECT_TRUE(format == Rendering::TextureFormat::BC7_SRGB || format == Rendering::TextureFormat::RGBA8_SRGB)
        << "the sheet binds format " << static_cast<uint32_t>(format) << ", which does not decode sRGB";
}

// A map that a project marked linear by hand draws as it did before the surface's declaration
// applied, and its stored row stays as the person set it.
TEST_F(ParticleSixWayMaps, AMapMarkedLinearByHandDrawsAsBefore)
{
    const fs::path path = WriteFlatMap(128, 128, 128);
    const GUID map = Import(path);
    ASSERT_TRUE(Registry().SetMetaValue(path, kTextureColorSpaceMetaKey, "linear"));
    Material* material = RegisterSixWayParticles(map, map);
    ASSERT_NE(material, nullptr);
    if (HasFailure())
        return;
    EXPECT_EQ(BoundFormat(*material, kPositiveAxes), Rendering::TextureFormat::RGBA8_UNORM);
    const float data = AsData(128);
    ExpectResponses(LitFromEachAxis(*material), {data, data, data, data, data, data});
    std::string stored;
    EXPECT_TRUE(Registry().TryGetMetaValue(path, kTextureColorSpaceMetaKey, stored));
    EXPECT_EQ(stored, "linear");
}

// A response map is data even where its asset says sRGB: the surface's declaration wins for the
// session, and the asset's stored row is not rewritten.
TEST_F(ParticleSixWayMaps, AMapMarkedSrgbStillReadsAsDataAndKeepsItsRow)
{
    const fs::path path = WriteFlatMap(128, 128, 128);
    const GUID map = Import(path);
    ASSERT_TRUE(Registry().SetMetaValue(path, kTextureColorSpaceMetaKey, "srgb"));
    Material* material = RegisterSixWayParticles(map, map);
    ASSERT_NE(material, nullptr);
    if (HasFailure())
        return;
    EXPECT_EQ(BoundFormat(*material, kPositiveAxes), Rendering::TextureFormat::RGBA8_UNORM);
    const float data = AsData(128);
    ExpectResponses(LitFromEachAxis(*material), {data, data, data, data, data, data});
    std::string stored;
    EXPECT_TRUE(Registry().TryGetMetaValue(path, kTextureColorSpaceMetaKey, stored));
    EXPECT_EQ(stored, "srgb");
}

// An export of a project whose sheet no Editor session drew stages the sheet's light maps as data: the export reads
// them from the sheet.
TEST_F(ParticleSixWayMaps, AnExportOfASheetThatNoSessionDrewStagesItsLightMapsAsData)
{
    const fs::path positivePath = WriteFlatMap(128, 128, 128);
    const fs::path negativePath = WriteFlatMap(64, 64, 64);
    const fs::path sheetPath = WriteSheet(Import(positivePath).ToString(), Import(negativePath).ToString());
    Import(sheetPath);
    for (const fs::path& path : {positivePath, negativePath})
        EXPECT_EQ(ExportedColorSpace(path, {positivePath, negativePath, sheetPath}), "linear")
            << path.filename().string();
}

// A sheet that names its light maps by their project paths, as scripts and the docs write it, exports them as data too.
TEST_F(ParticleSixWayMaps, AnExportOfASheetThatNamesItsLightMapsByPathStagesThemAsData)
{
    const fs::path positivePath = WriteFlatMap(128, 128, 128);
    const fs::path negativePath = WriteFlatMap(64, 64, 64);
    Import(positivePath);
    Import(negativePath);
    const fs::path sheetPath = WriteSheet(positivePath.filename().string(), negativePath.filename().string());
    Import(sheetPath);
    for (const fs::path& path : {positivePath, negativePath})
        EXPECT_EQ(ExportedColorSpace(path, {positivePath, negativePath, sheetPath}), "linear")
            << path.filename().string();
}

// A light map that a person set to sRGB holds data all the same: the export stages it as data, as the Editor reads it.
TEST_F(ParticleSixWayMaps, AnExportStagesALightMapMarkedSrgbAsData)
{
    const fs::path path = WriteFlatMap(128, 128, 128);
    const GUID map = Import(path);
    ASSERT_TRUE(Registry().SetMetaValue(path, kTextureColorSpaceMetaKey, "srgb"));
    const fs::path sheetPath = WriteSheet(map.ToString(), map.ToString());
    Import(sheetPath);
    EXPECT_EQ(ExportedColorSpace(path, {path, sheetPath}), "linear");
}

// A declaration that turns a texture from color into data warns once for that texture: where the
// texture is marked sRGB, and where a color slot binds it. The warning names the texture, the
// material and the slot, and states the fix.
TEST_F(ParticleSixWayMaps, ADeclarationThatTurnsColorIntoDataWarnsOncePerTexture)
{
    const fs::path markedPath = WriteFlatMap(128, 128, 128);
    const GUID marked = Import(markedPath);
    ASSERT_TRUE(Registry().SetMetaValue(markedPath, kTextureColorSpaceMetaKey, "srgb"));
    const fs::path sheetPath = WriteFlatMap(200, 200, 200);
    const GUID sheet = Import(sheetPath);
    const GUID other = Import(WriteFlatMap(90, 90, 90));
    ASSERT_NE(RegisterSixWayParticles(other, other, sheet), nullptr) << "the sheet's color bind";

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("ParticleSixWayMaps log-capture self test");
        ASSERT_NE(RegisterSixWayParticles(marked, sheet), nullptr);
        // A stored write drops the bind's session value, so the second bind turns the texture into
        // data again: only the once-per-texture rule keeps its warning count at one.
        ASSERT_TRUE(Registry().SetMetaValue(markedPath, kTextureColorSpaceMetaKey, "srgb"));
        ASSERT_NE(RegisterSixWayParticles(marked, sheet), nullptr);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "log-capture self test"), 1u);
    for (const fs::path& path : {markedPath, sheetPath})
    {
        const std::string name = path.filename().string();
        EXPECT_EQ(TestLog::CountLinesContaining(lines, name), 1u) << name;
        const std::string warning = TestLog::FirstLineContaining(lines, name);
        EXPECT_NE(warning.find("Particle Material"), std::string::npos) << warning;
        EXPECT_NE(warning.find(path == markedPath ? "positiveAxesMap" : "negativeAxesMap"), std::string::npos)
            << warning;
        EXPECT_NE(warning.find("texture of its own"), std::string::npos) << warning;
    }
}

// The baked sample (Engine/Tests/Fixtures/SixWaySmoke, made by its generate_fixture.py) lit from
// each signed axis at a texel of the first puff reads the bytes its maps store.
TEST_F(ParticleSixWayMaps, TheSampleSmokeIsLitFromEverySignedAxisByItsStoredResponses)
{
    const fs::path positivePath = CopySampleTexture("smoke_sixway_positive.png");
    const fs::path negativePath = CopySampleTexture("smoke_sixway_negative.png");
    Material* material = RegisterSixWayParticles(Import(positivePath), Import(negativePath));
    ASSERT_NE(material, nullptr);
    if (HasFailure())
        return;
    const Image::Image8 positive = DecodeRgb(positivePath);
    const Image::Image8 negative = DecodeRgb(negativePath);
    ASSERT_EQ(positive.Width, 128u);
    ASSERT_EQ(negative.Width, 128u);
    // Up and to the right of the first puff's center (32, 32), over its lump: the six bytes differ.
    constexpr int kX = 40, kY = 26;
    const size_t texel = (size_t(kY) * positive.Width + kX) * 3;
    ExpectResponses(LitFromEachAxis(*material, kX, kY),
                    {AsData(positive.Pixels[texel]), AsData(positive.Pixels[texel + 1]),
                     AsData(positive.Pixels[texel + 2]), AsData(negative.Pixels[texel]),
                     AsData(negative.Pixels[texel + 1]), AsData(negative.Pixels[texel + 2])});
}
