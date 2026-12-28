#include <gtest/gtest.h>
#include "Mathematics/Vector3.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "FragmentDiscardOrder.h"
#include "TestUtils.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

// Exercise the real composer and shaderc: instancing, camera basis varyings,
// atlas sampling, scene lights, shadows, and six-way ambient all share adapters.
TEST(ParticleShaderCompose, SurfaceCompilesWithoutParticleInstanceBuffer)
{
    const bool original = IsCompatShaderProfile();
    for (bool compat : {false, true})
    {
        SetCompatShaderProfile(compat);
        MaterialDocument doc;
        doc.materialName = "Particle asset preview";
        doc.surfaceShader = "Surfaces/particle_surface.glsl";
        doc.lightingModel = "Unlit";
        doc.alphaMode = MaterialAlphaMode::Blend;
        MaterialBuildContext ctx;
        ctx.AdapterShaderDir = Tests::GetAdapterShaderDir();
        ctx.PackageShaderDirs = {ctx.AdapterShaderDir};
        ctx.CacheRoot = std::filesystem::temp_directory_path() / "ge_particle_asset_preview";
        const auto result = BuildMaterialToShaderPackage(doc, ctx.AdapterShaderDir / "Particle.material",
            "ParticlePreview", ctx, ShaderSourceKind::SpirV, MaterialKeyword::Instanced,
            VertexAttributeFlags::StandardMesh);
        for (const auto& error : result.errors) ADD_FAILURE() << error;
        EXPECT_TRUE(result.success);
        std::filesystem::remove_all(ctx.CacheRoot);
    }
    SetCompatShaderProfile(original);
}

namespace
{
// One particle program variant: profile, lighting (0 unlit, 1 lit, 2 six-way), texture sheet, clustered
// lighting with shadows and image-based light, emission texture, and six-way packing.
struct ParticleVariant
{
    bool Compat = false;
    int Lighting = 0;
    bool Textured = false;
    bool Clustered = false;
    bool Emission = false;
    int Packing = 0;
    // The fog pass keywords the late transparent pass adds (HeightFog, VolumetricFog), on a clustered variant.
    MaterialKeyword Fog = MaterialKeyword::None;
};

std::vector<ParticleVariant> EveryParticleVariant()
{
    std::vector<ParticleVariant> variants;
    for (bool compat : {false, true})
    for (int lighting = 0; lighting < 3; ++lighting)
    for (bool textured : {false, true})
    for (bool clustered : {false, true})
    for (bool emission : {false, true})
    for (int packing = 0; packing < (lighting == 2 ? 3 : 1); ++packing)
        variants.push_back({compat, lighting, textured, clustered, emission, packing});
    return variants;
}

std::string Describe(const ParticleVariant& variant)
{
    return std::string(variant.Compat ? "compatibility profile" : "native profile") +
           " lighting=" + std::to_string(variant.Lighting) + " textured=" + std::to_string(variant.Textured) +
           " clustered=" + std::to_string(variant.Clustered) + " emission=" + std::to_string(variant.Emission) +
           " packing=" + std::to_string(variant.Packing);
}

MaterialBuildResult BuildParticleVariant(const ParticleVariant& variant)
{
    SetCompatShaderProfile(variant.Compat);
    MaterialDocument doc;
    doc.materialName = "Particle test";
    doc.vertexModifier = "Particles/particle_vertex.glsl";
    doc.surfaceShader = "Surfaces/particle_surface.glsl";
    doc.lightingModel = variant.Lighting ? "StandardPBR" : "Unlit";
    doc.alphaMode = MaterialAlphaMode::Blend;
    doc.doubleSided = true;
    doc.keywords = {"PARTICLE_BUFFER"};
    if (variant.Lighting) doc.keywords.push_back("PARTICLE_LIT");
    if (variant.Lighting == 2) doc.keywords.push_back("SIX_WAY");
    if (variant.Packing == 1) doc.keywords.push_back("SIX_WAY_RGBA");
    if (variant.Packing == 2) doc.keywords.push_back("SIX_WAY_TOP_LEFT_RIGHT_BOTTOM_BACK_FRONT");
    if (variant.Emission) doc.keywords.push_back("PARTICLE_EMISSION_TEXTURE");
    if (variant.Textured) doc.keywords.push_back("PARTICLE_TEXTURE");
    MaterialBuildContext ctx;
    ctx.AdapterShaderDir = Tests::GetAdapterShaderDir();
    ctx.PackageShaderDirs = {ctx.AdapterShaderDir};
    ctx.CacheRoot = std::filesystem::temp_directory_path() / ("ge_particle_shader_" + std::to_string(variant.Lighting) +
                                                              std::to_string(variant.Textured) + std::to_string(variant.Clustered));
    auto result = BuildMaterialToShaderPackage(doc, ctx.AdapterShaderDir / "Particle.material",
        "ParticleTest", ctx, ShaderSourceKind::SpirV, variant.Clustered ? MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL | variant.Fog
                                                    : MaterialKeyword::Instanced,
        variant.Textured ? VertexAttributeFlags::StandardMeshWithTangent | VertexAttributeFlags::HasColor | VertexAttributeFlags::HasUV1 |
                           VertexAttributeFlags::HasUV2 | VertexAttributeFlags::HasUV3 | VertexAttributeFlags::HasUV4 | VertexAttributeFlags::HasUV5 |
                           VertexAttributeFlags::HasUV6 | VertexAttributeFlags::HasUV7 : VertexAttributeFlags::StandardMesh);
    std::filesystem::remove_all(ctx.CacheRoot);
    return result;
}

struct RestoreProfile
{
    bool original = IsCompatShaderProfile();
    ~RestoreProfile() { SetCompatShaderProfile(original); }
};
} // namespace

TEST(ParticleShaderCompose, AllLightingAndTextureVariantsCompile)
{
    RestoreProfile restoreProfile;
    for (const ParticleVariant& variant : EveryParticleVariant())
    {
        SCOPED_TRACE(Describe(variant));
        const auto result = BuildParticleVariant(variant);
        for (const auto& error : result.errors) ADD_FAILURE() << error;
        ASSERT_TRUE(result.success);
        ASSERT_NE(result.package, nullptr);
        EXPECT_FALSE(result.package->stageBytes.at("vs").empty());
        EXPECT_FALSE(result.package->stageBytes.at("fs").empty());
        if (variant.Compat)
        {
            bool particleBinding = false;
            for (const auto& set : result.package->meta.Sets)
                if (set.Set == 0)
                    for (const auto& binding : set.Bindings)
                        if (binding.Binding == 29 && binding.Name == "ParticleInstances")
                            particleBinding = true;
            EXPECT_TRUE(particleBinding);
        }
    }
}

// A discarded pixel stops contributing to its 2x2 quad, so a derivative taken after a discard, or a
// sample that takes its level from one, is undefined in the pixels that keep shading; a trail's zero
// end discards helper pixels while their neighbours still sample. Every unlit particle takes its
// gradients before the first discard, and lit particles, whose adapter lighting reads derivatives,
// do not discard.
TEST(ParticleShaderCompose, NoDerivativeReadFollowsADiscard)
{
    RestoreProfile restoreProfile;
    const std::vector<ParticleVariant> variants = EveryParticleVariant();
    size_t unlit = 0;
    size_t unlitDiscarding = 0;
    size_t litDiscarding = 0;
    for (const ParticleVariant& variant : variants)
    {
        SCOPED_TRACE(Describe(variant));
        const auto result = BuildParticleVariant(variant);
        ASSERT_TRUE(result.success);
        ASSERT_NE(result.package, nullptr);
        const auto order = Tests::ReadDiscardOrder(result.package->stageBytes.at("fs"));
        EXPECT_EQ(order.DerivativeReadsAfterFirstDiscard, 0)
            << "a derivative, or a sample or level query that reads one, follows a discard";
        unlit += variant.Lighting == 0 ? 1u : 0u;
        unlitDiscarding += variant.Lighting == 0 && order.Discards ? 1u : 0u;
        litDiscarding += variant.Lighting != 0 && order.Discards ? 1u : 0u;
    }
    EXPECT_EQ(unlitDiscarding, unlit) << "positive control: every unlit particle fragment variant discards";
    EXPECT_EQ(litDiscarding, 0u) << "a lit particle fragment variant discards";
}

namespace
{
// A standard surface material in `alphaMode`, compiled for the world pass with the fog keywords.
MaterialBuildResult BuildFoggedStandardMaterial(MaterialAlphaMode alphaMode, MaterialKeyword fog)
{
    MaterialDocument doc;
    doc.materialName = "Fogged standard";
    doc.lightingModel = "StandardPBR";
    doc.alphaMode = alphaMode;
    MaterialBuildContext ctx;
    ctx.AdapterShaderDir = Tests::GetAdapterShaderDir();
    ctx.PackageShaderDirs = {ctx.AdapterShaderDir};
    ctx.CacheRoot = std::filesystem::temp_directory_path() /
                    ("ge_fogged_standard_" + std::to_string(static_cast<int>(alphaMode)));
    auto result = BuildMaterialToShaderPackage(
        doc, ctx.AdapterShaderDir / "FoggedStandard.material", "FoggedStandard", ctx, ShaderSourceKind::SpirV,
        MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL | fog,
        VertexAttributeFlags::StandardMeshWithTangent);
    std::filesystem::remove_all(ctx.CacheRoot);
    return result;
}
} // namespace

// The fog is applied after a surface may have discarded (an alpha-tested opaque, a trail's zero end), so
// it reads no derivative: the sky backdrop, the froxel volume and the irradiance cube are sampled at an
// explicit level. Every colour variant that takes the fog is read, alpha-tested opaques included.
TEST(ParticleShaderCompose, NoDerivativeReadFollowsADiscardInAFoggedVariant)
{
    RestoreProfile restoreProfile;
    SetCompatShaderProfile(false);
    constexpr MaterialKeyword kBothFogs = MaterialKeyword::HeightFog | MaterialKeyword::VolumetricFog;
    size_t discarding = 0;
    for (ParticleVariant variant : EveryParticleVariant())
    {
        if (variant.Compat || !variant.Clustered)
            continue;
        variant.Fog = kBothFogs;
        SCOPED_TRACE(Describe(variant) + " with both fogs");
        const auto result = BuildParticleVariant(variant);
        for (const auto& error : result.errors) ADD_FAILURE() << error;
        ASSERT_TRUE(result.success);
        const auto order = Tests::ReadDiscardOrder(result.package->stageBytes.at("fs"));
        EXPECT_EQ(order.DerivativeReadsAfterFirstDiscard, 0)
            << "a derivative, or a sample or level query that reads one, follows a discard";
        discarding += order.Discards ? 1u : 0u;
    }
    for (MaterialAlphaMode alphaMode : {MaterialAlphaMode::Opaque, MaterialAlphaMode::Mask, MaterialAlphaMode::Blend})
    {
        SCOPED_TRACE("standard surface, alpha mode " + std::to_string(static_cast<int>(alphaMode)));
        const auto result = BuildFoggedStandardMaterial(alphaMode, kBothFogs);
        for (const auto& error : result.errors) ADD_FAILURE() << error;
        ASSERT_TRUE(result.success);
        const auto order = Tests::ReadDiscardOrder(result.package->stageBytes.at("fs"));
        EXPECT_EQ(order.DerivativeReadsAfterFirstDiscard, 0)
            << "a derivative, or a sample or level query that reads one, follows a discard";
        if (alphaMode == MaterialAlphaMode::Mask)
        {
            EXPECT_TRUE(order.Discards) << "positive control: the alpha-tested variant discards";
        }
        discarding += order.Discards ? 1u : 0u;
    }
    EXPECT_GT(discarding, 1u) << "positive control: the fogged variants read include discarding ones";
}

namespace
{
// A headless device for the compute probes, or null when the machine has no GPU backend.
std::unique_ptr<IDevice> CreateProbeDevice(const char* applicationName)
{
#ifdef _WIN32
    _putenv_s("GE_HEADLESS_TEST", "1");
#else
    setenv("GE_HEADLESS_TEST", "1", 1);
#endif
    DeviceDesc desc;
    desc.applicationName = applicationName;
#ifdef __APPLE__
    desc.preferredAPI = GraphicsAPI::Metal;
#else
    desc.preferredAPI = GraphicsAPI::Vulkan;
#endif
    desc.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        return nullptr;
    return device;
}

// Runs `source`, a compute shader of one invocation that writes `count` floats to the storage buffer at
// binding 0, and returns the floats. Returns an empty vector after it reports a failure.
std::vector<float> ReadBackProbe(IDevice& device, const char* debugName, const std::string& source, size_t count)
{
    ShaderProgramCompileRequest request;
    request.debugName = debugName;
    request.baseDirectory = Tests::GetAdapterShaderDir();
    request.includeDirs = {request.baseDirectory};
    request.cacheRoot = std::filesystem::temp_directory_path() / (std::string("ge_") + debugName);
    ShaderStageCompileSpec stage;
    stage.stage = "cs";
    stage.sourcePath = std::string(debugName) + ".comp";
    stage.inlineSource = source;
    request.stages.push_back(stage);
    ShaderProgramCompileResult compiled;
    std::string error;
    if (!ShaderCompileService::CompileProgramToCache(request, device.PreferredShaderSource(), compiled, &error))
    {
        ADD_FAILURE() << error;
        return {};
    }
    device.BeginFrame();
    BufferDesc outputDesc;
    outputDesc.size = count * sizeof(float);
    outputDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc);
    outputDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    const auto output = device.CreateBuffer(outputDesc);
    BufferDesc readbackDesc;
    readbackDesc.size = outputDesc.size;
    readbackDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    readbackDesc.memoryUsage = BufferMemoryUsage::Readback;
    const auto readback = device.CreateBuffer(readbackDesc);
    DescriptorSetLayoutDesc layout;
    DescriptorBinding binding;
    binding.binding = 0; binding.type = DescriptorType::StorageBuffer; binding.count = 1; binding.shaderStages = 0x20;
    layout.bindings.push_back(binding);
    PipelineDesc pipelineDesc;
    pipelineDesc.type = PipelineType::Compute;
    pipelineDesc.computeShader = compiled.stageBytes.at("cs");
    pipelineDesc.descriptorSetLayouts.push_back(layout);
    const auto pipeline = device.CreatePipeline(pipelineDesc);
    DescriptorSetDesc setDesc; setDesc.layout = layout; setDesc.transient = false;
    const auto set = device.CreateDescriptorSet(setDesc);
    std::vector<float> values;
    if (output.IsValid() && readback.IsValid() && pipeline != INVALID_PIPELINE_HANDLE && set.IsValid())
    {
        device.UpdateStorageBufferBinding(set, 0, output, 0, outputDesc.size);
        auto command = device.CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin(); command->SetPipeline(pipeline); command->BindDescriptorSet(0, set, pipeline);
        command->Dispatch(1, 1, 1);
        command->Barrier(ResourceBarrier::CreateBufferBarrier(output, ResourceState::UnorderedAccess, ResourceState::CopySource));
        command->CopyBuffer(output, readback, outputDesc.size, 0, 0);
        command->End();
        std::vector<CommandList*> commands{command.get()};
        device.ExecuteCommandLists(commands); device.FinalizeFrame(); device.WaitForIdle();
        if (const auto* mapped = static_cast<const float*>(device.MapBuffer(readback)))
        {
            values.assign(mapped, mapped + count);
            device.UnmapBuffer(readback);
        }
    }
    else
        ADD_FAILURE() << "the probe's buffers, pipeline or descriptor set were not created";
    if (set.IsValid()) device.DestroyDescriptorSet(set);
    if (pipeline != INVALID_PIPELINE_HANDLE) device.DestroyPipeline(pipeline);
    if (output.IsValid()) device.DestroyBuffer(output);
    if (readback.IsValid()) device.DestroyBuffer(readback);
    std::filesystem::remove_all(request.cacheRoot);
    return values;
}

// The text of `relativePath` in the staged shader folder: the copy that the engine composes at run time.
std::string ReadStagedShader(const char* relativePath)
{
    std::ifstream input(Tests::GetAdapterShaderDir() / relativePath, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// The text from `begin` up to `end` (not included), or empty when either is missing.
std::string ShaderRegion(const std::string& source, const std::string& begin, const std::string& end)
{
    const size_t from = source.find(begin);
    const size_t to = from == std::string::npos ? std::string::npos : source.find(end, from);
    return to == std::string::npos ? std::string() : source.substr(from, to - from);
}

// The function that starts with `signature`, up to its closing brace at column 0, or empty.
std::string ShaderFunction(const std::string& source, const std::string& signature)
{
    const std::string region = ShaderRegion(source, signature, "\n}\n");
    return region.empty() ? region : region + "\n}\n";
}

std::string Glsl(const Mathematics::Vector3& value)
{
    return "vec3(" + std::to_string(value.x) + ", " + std::to_string(value.y) + ", " + std::to_string(value.z) + ")";
}

Mathematics::Vector3 Times(const Mathematics::Vector3& a, const Mathematics::Vector3& b)
{
    return {a.x * b.x, a.y * b.y, a.z * b.z};
}
} // namespace

// Along each of its six signed axes, a lit particle takes the sum that GE_EvaluateIBL takes along a normal (irradiance
// times tint, plus the ambient floor), weighted by the axis response, and the water above takes its share. The code is
// the staged shaders'; the environment block and the irradiance cube are stubs.
TEST(ParticleShaderCompose, LitParticleAmbientTakesTheAmbientFloorAndTheGradientTint)
{
    const std::string adapter = ReadStagedShader("Adapters/adapter_forward.glsl");
    const std::string ambient = ShaderRegion(adapter, "    vec3 responseAmbient = vec3(0.0);", "  #elif defined(GE_IBL_ENABLED)");
    ASSERT_FALSE(ambient.empty()) << "the particle ambient block moved in adapter_forward.glsl";
    const std::string ibl = ReadStagedShader("Includes/ibl.glsl");
    const std::string tintFunction = ShaderFunction(ibl, "vec3 GE_AmbientGradientTint(vec3 normalWS)");
    const std::string floorFunction = ShaderFunction(ibl, "vec3 GE_AmbientFloor(vec3 normalWS)");
    ASSERT_FALSE(tintFunction.empty() || floorFunction.empty()) << "the ambient functions moved in ibl.glsl";
    auto device = CreateProbeDevice("Particle ambient test");
    if (!device) GTEST_SKIP() << "No headless GPU backend";

    using Mathematics::Vector3;
    const Vector3 baseColor(0.5f, 0.8f, 1.0f);
    const Vector3 irradiance(0.4f, 0.5f, 0.6f);
    const Vector3 floorSky(0.3f, 0.2f, 0.1f), floorEquator(0.06f, 0.05f, 0.04f), floorGround(0.01f, 0.02f, 0.03f);
    const Vector3 tintSky(1.0f, 0.5f, 0.25f), tintEquator(0.5f, 0.5f, 0.5f), tintGround(0.25f, 0.5f, 1.0f);
    const std::string source = R"glsl(#version 450
#define GE_IBL_ENABLED
#include "Includes/water_light.glsl"
layout(local_size_x = 1) in;
layout(set=0,binding=0,std430) buffer Output { float values[]; } result;
struct ProbeEnvironment
{
    vec4 ambientFloorParams;
    vec4 ambientFloorSky, ambientFloorEquator, ambientFloorGround;
    vec4 ambientTintSky, ambientTintEquator, ambientTintGround;
};
ProbeEnvironment Env;
vec3 g_Irradiance;
vec3 GE_SampleEnvironmentIrradiance(vec3 directionWS, float groundParticipation) { return g_Irradiance; }
)glsl" + tintFunction + floorFunction + R"glsl(
struct ProbeSurfaceOutput { vec3 baseColor; mat3 particleBasis; vec3 particlePositive; vec3 particleNegative; };
vec3 ParticleAmbient(ProbeSurfaceOutput so)
{
    vec3 finalColor = vec3(0.0);
    float ambientMultiplier = 1.0;
)glsl" + ambient + R"glsl(
    return finalColor;
}
void Store(int index, vec3 value)
{
    for (int i = 0; i < 3; ++i)
        result.values[index * 3 + i] = value[i];
}
void main()
{
    ProbeSurfaceOutput so;
    so.baseColor = )glsl" + Glsl(baseColor) + R"glsl(;
    so.particleBasis = mat3(1.0);
    so.particlePositive = vec3(1.0);
    so.particleNegative = vec3(1.0);
    Env.ambientTintSky = vec4(1.0);
    Env.ambientTintEquator = vec4(1.0);
    Env.ambientTintGround = vec4(1.0);
    Env.ambientFloorSky = vec4()glsl" + Glsl(floorSky) + R"glsl(, 0.0);
    Env.ambientFloorEquator = vec4()glsl" + Glsl(floorEquator) + R"glsl(, 0.0);
    Env.ambientFloorGround = vec4()glsl" + Glsl(floorGround) + R"glsl(, 0.0);
    // A black environment under a flat floor, then under a gradient floor.
    g_Irradiance = vec3(0.0);
    Env.ambientFloorParams = vec4(1.0, 0.0, 0.0, 0.0);
    Store(0, ParticleAmbient(so));
    Env.ambientFloorParams.x = 2.0;
    Store(1, ParticleAmbient(so));
    // A horizontal sprite that answers only along its +Z, which points up in the world.
    so.particleBasis = mat3(vec3(1, 0, 0), vec3(0, 0, -1), vec3(0, 1, 0));
    so.particlePositive = vec3(0.0, 0.0, 1.0);
    so.particleNegative = vec3(0.0);
    Store(2, ParticleAmbient(so));
    // A lit environment with no floor, under the gradient tint and then under white tints.
    so.particleBasis = mat3(1.0);
    so.particlePositive = vec3(1.0);
    so.particleNegative = vec3(1.0);
    Env.ambientFloorParams.x = 0.0;
    g_Irradiance = )glsl" + Glsl(irradiance) + R"glsl(;
    Env.ambientTintSky = vec4()glsl" + Glsl(tintSky) + R"glsl(, 1.0);
    Env.ambientTintEquator = vec4()glsl" + Glsl(tintEquator) + R"glsl(, 1.0);
    Env.ambientTintGround = vec4()glsl" + Glsl(tintGround) + R"glsl(, 1.0);
    Store(3, ParticleAmbient(so));
    // The same environment under a flat floor: the tint scales the irradiance and not the floor.
    Env.ambientFloorParams.x = 1.0;
    Store(5, ParticleAmbient(so));
    Env.ambientFloorParams.x = 0.0;
    Env.ambientTintSky = vec4(1.0);
    Env.ambientTintEquator = vec4(1.0);
    Env.ambientTintGround = vec4(1.0);
    Store(4, ParticleAmbient(so));
    // The same environment and a flat floor, five meters under water.
    Env.ambientFloorParams.x = 1.0;
    ge_waterLight = GE_WaterLight(vec3(0.3, 0.06, 0.03), 5.0);
    Store(6, ParticleAmbient(so));
}
)glsl";
    const std::vector<float> values = ReadBackProbe(*device, "ParticleAmbientProbe", source, 21);
    ASSERT_EQ(values.size(), 21u);

    // The six axes of the identity basis: +Y reads the sky slot, -Y the ground slot, the four others the equator.
    const Vector3 gradientFloor = (floorSky + floorGround + floorEquator * 4.0f) / 6.0f;
    const Vector3 gradientTint = (tintSky + tintGround + tintEquator * 4.0f) / 6.0f;
    // The mean way of the sky's rays through five meters of water: 5 / 0.86.
    const Vector3 waterShare(std::exp(-0.3f * 5.0f / 0.86f), std::exp(-0.06f * 5.0f / 0.86f),
                             std::exp(-0.03f * 5.0f / 0.86f));
    const std::array<std::pair<const char*, Vector3>, 7> expected{{
        {"a flat floor over a black environment", Times(floorSky, baseColor)},
        {"a gradient floor over a black environment", Times(gradientFloor, baseColor)},
        {"a gradient floor on the up axis of a horizontal sprite", Times(floorSky / 6.0f, baseColor)},
        {"a tinted environment with no floor", Times(Times(irradiance, gradientTint), baseColor)},
        {"an environment under white tints with no floor", Times(irradiance, baseColor)},
        {"a tinted environment under a flat floor", Times(Times(irradiance, gradientTint) + floorSky, baseColor)},
        {"an environment and a floor under water", Times(Times(irradiance + floorSky, baseColor), waterShare)},
    }};
    for (size_t index = 0; index < expected.size(); ++index)
        for (size_t channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(values[index * 3 + channel], expected[index].second[channel], 1e-5f)
                << expected[index].first << ", channel " << channel;
}

TEST(ParticleShaderCompose, SixWayResponseReadsBackEverySignedAxis)
{
    const std::string shadedBasis = ShaderRegion(ReadStagedShader("Adapters/adapter_forward.glsl"),
                                                 "    vec3 V = normalize(si.viewDirWS);", "    float ambientMultiplier = 1.0;");
    ASSERT_FALSE(shadedBasis.empty()) << "the view direction moved in adapter_forward.glsl";
    auto device = CreateProbeDevice("Particle six-way test");
    if (!device) GTEST_SKIP() << "No headless GPU backend";
    const std::string source = R"glsl(#version 450
#define GE_USER_PARTICLE_LIT
#include "Includes/particle_six_way.glsl"
#include "Includes/particle_billboard.glsl"
#include "Includes/particle_mesh_animation.glsl"
layout(local_size_x = 1) in;
layout(set=0,binding=0,std430) buffer Output { float responses[]; } result;
struct ProbeSurfaceInput { vec3 viewDirWS; };
struct ProbeSurfaceOutput { mat3 particleBasis; };
// The basis that the forward adapter shades with when the eye is along `viewDirection` from the sprite.
mat3 ShadedBasis(mat3 basis, vec3 viewDirection)
{
    ProbeSurfaceInput si;
    si.viewDirWS = viewDirection;
    ProbeSurfaceOutput so;
    so.particleBasis = basis;
)glsl" + shadedBasis + R"glsl(
    return so.particleBasis;
}
void main()
{
    vec3 positive = vec3(0.1,0.2,0.3), negative = vec3(0.4,0.5,0.6);
    for (int i=0; i<6; ++i)
    {
        vec3 direction = vec3(0.0); direction[i%3] = i<3 ? 1.0 : -1.0;
        result.responses[i] = GE_SixWayResponse(positive,negative,direction);
    }
    result.responses[6] = GE_SixWayResponse(positive,negative,vec3(1.0));
    result.responses[7] = GE_SixWayResponse(vec3(1.0),vec3(1.0),vec3(-3,2,1));
    // A second view rotates the sprite basis by 90 degrees around Z.
    mat3 basis = mat3(vec3(0,1,0),vec3(-1,0,0),vec3(0,0,1));
    result.responses[8] = GE_SixWayResponse(positive,negative,transpose(basis)*vec3(1,0,0));
    result.responses[9] = GE_SixWayResponse(positive,negative,vec3(0));
    mat3 cameraA = mat3(vec3(1,0,0),vec3(0,1,0),vec3(0,0,-1));
    mat3 cameraB = mat3(vec3(0,0,-1),vec3(0,1,0),vec3(-1,0,0));
    mat3 a = GE_ParticleBillboardBasis(mat3(1),cameraA,cameraA[2],vec3(0,1,0),1u,0u,0.0);
    mat3 b = GE_ParticleBillboardBasis(mat3(1),cameraB,cameraB[2],vec3(0,1,0),1u,0u,0.0);
    result.responses[10] = dot(a[0],vec3(1,0,0));
    result.responses[11] = dot(a[2],vec3(0,0,-1));
    result.responses[12] = dot(b[0],vec3(0,0,-1));
    result.responses[13] = dot(b[2],vec3(-1,0,0));
    mat3 velocity = GE_ParticleBillboardBasis(mat3(1),cameraA,cameraA[2],vec3(0,1,1),2u,0u,0.0);
    mat3 projected = GE_ParticleBillboardBasis(mat3(1),cameraA,cameraA[2],vec3(0,1,1),3u,0u,0.0);
    result.responses[14] = dot(velocity[1],normalize(vec3(0,1,1)));
    result.responses[15] = dot(projected[1],vec3(0,1,0));
    result.responses[16] = dot(projected[0],vec3(1,0,0)); // no mirrored atlas
    mat3 rotated = GE_ParticleBillboardBasis(mat3(1),cameraA,cameraA[2],vec3(0),1u,0u,1.57079632679);
    result.responses[17] = dot(rotated[0],vec3(0,1,0));
    // Orbit from front to back and above: the world-oriented sprite axes do not change (18-20).
    // Camera A is behind the sprite (+Z points away from it), camera B in front. The shading turns
    // the response's +Z toward the eye: light from the eye's side reads the front value from both
    // sides (21-22), light from beyond the sprite reads the back value (54), and right stays (55).
    mat3 worldA = GE_ParticleBillboardBasis(mat3(1),cameraA,cameraA[2],vec3(0),0u,0u,0.0);
    mat3 worldB = GE_ParticleBillboardBasis(mat3(1),mat3(1),vec3(0,0,1),vec3(0),0u,0u,0.0);
    mat3 above = mat3(vec3(1,0,0),vec3(0,0,1),vec3(0,1,0));
    mat3 worldC = GE_ParticleBillboardBasis(mat3(1),above,above[2],vec3(0),0u,0u,0.0);
    result.responses[18] = dot(worldA[2],vec3(0,0,1));
    result.responses[19] = length(worldA[2]-worldB[2]);
    result.responses[20] = length(worldA[0]-worldC[0])+length(worldA[1]-worldC[1]);
    mat3 shadedA = ShadedBasis(worldA,cameraA[2]);
    result.responses[21] = GE_SixWayResponse(positive,negative,transpose(shadedA)*cameraA[2]);
    result.responses[22] = GE_SixWayResponse(positive,negative,transpose(ShadedBasis(worldB,vec3(0,0,1)))*vec3(0,0,1));
    vec3 decodedPositive, decodedNegative;
    float opacity, emissive;
    GE_DecodeSixWayRGBA(vec4(0.1,0.2,0.3,0.4),vec4(0.5,0.6,0.7,0.8),
                        decodedPositive,decodedNegative,opacity,emissive);
    for (int i=0;i<3;++i) { result.responses[23+i]=decodedPositive[i]; result.responses[26+i]=decodedNegative[i]; }
    result.responses[29]=opacity; result.responses[30]=emissive;
    vec3 glow=GE_ParticleEmission(vec3(0.2,0.4,0.6),vec4(1,0.5,0.25,1),5.0);
    for (int i=0;i<3;++i) result.responses[31+i]=glow[i];
    result.responses[34]=length(GE_ParticleEmission(vec3(1),vec4(1),0.0));
    GE_DecodeSixWayTopLeftRightBottomBackFront(vec3(0.1,0.2,0.3),vec3(0.5,0.6,0.7),decodedPositive,decodedNegative);
    for (int i=0;i<3;++i) { result.responses[35+i]=decodedPositive[i]; result.responses[38+i]=decodedNegative[i]; }
    vec3 toEye = vec3(1,0,-2);
    mat3 facing = GE_ParticleBillboardBasis(mat3(1),cameraA,toEye,vec3(0),5u,0u,0.0);
    result.responses[41] = dot(facing[2],normalize(toEye));
    result.responses[42] = abs(dot(facing[0],facing[2]))+abs(dot(facing[1],facing[2]));
    mat3 groundA = GE_ParticleBillboardBasis(mat3(1),cameraA,toEye,vec3(0),6u,0u,0.0);
    mat3 groundB = GE_ParticleBillboardBasis(mat3(1),cameraB,-toEye,vec3(0),6u,0u,0.0);
    result.responses[43] = dot(groundA[2],vec3(0,1,0));
    result.responses[44] = length(groundA[0]-groundB[0])+length(groundA[1]-groundB[1]);
    mat3 forward = GE_ParticleBillboardBasis(mat3(1),cameraA,toEye,vec3(1,2,3),7u,1u,0.0);
    result.responses[45] = dot(forward[2],normalize(vec3(1,2,3)));
    mat3 stationary = GE_ParticleBillboardBasis(mat3(1),cameraA,toEye,vec3(0),7u,1u,0.0);
    result.responses[46] = dot(stationary[2],vec3(0,0,1));
    mat3 pole = GE_ParticleBillboardBasis(mat3(1),cameraA,vec3(0,1,0),vec3(0),5u,0u,0.0);
    result.responses[47] = dot(pole[2],vec3(0,1,0));
    result.responses[48] = abs(dot(pole[0],pole[2]))+abs(dot(pole[1],pole[2]));
    // Full flap amplitude survives particle scaling, with a separate phase per index.
    result.responses[49] = GE_ParticleWingDisplacement(vec3(0,.25,0),0,0,1.57079632679,vec2(-.15,.15),.5).y;
    result.responses[50] = GE_ParticleWingDisplacement(vec3(0,.25,0),0,1,1.57079632679,vec2(-.15,.15),.5).y;
    result.responses[51] = GE_ParticleWingDisplacement(vec3(0,2,0),0,1,1.57079632679,vec2(-.15,.15),.5).y;
    result.responses[52] = GE_ParticleWingDisplacement(vec3(0,1,0),0,3,1.57079632679,vec2(-.15,.15),.5).y;
    result.responses[53] = GE_ParticleWingDisplacement(vec3(0,1,0),asin(.1),0,1,vec2(-.15,.15),.5).y;
    result.responses[54] = GE_SixWayResponse(positive,negative,transpose(shadedA)*vec3(0,0,1));
    result.responses[55] = GE_SixWayResponse(positive,negative,transpose(shadedA)*vec3(1,0,0));
    // Sprites that face the eye keep their basis: FaceCamera seen along its toward-camera axis, and
    // FaceCameraPosition seen from its eye off the camera's axis.
    result.responses[56] = GE_SixWayResponse(positive,negative,transpose(ShadedBasis(a,cameraA[2]))*cameraA[2]);
    result.responses[57] = GE_SixWayResponse(positive,negative,transpose(ShadedBasis(facing,normalize(toEye)))*normalize(toEye));
}
)glsl";
    const std::vector<float> values = ReadBackProbe(*device, "ParticleSixWayProbe", source, 58);
    ASSERT_EQ(values.size(), 58u);
    const std::array<float,58> expected{0.1f,0.2f,0.3f,0.4f,0.5f,0.6f,0.2f,1.0f,0.5f,0.0f,1,1,1,1,1,1,1,1,1,0,0,0.3f,0.3f,
        0.1f,0.2f,0.7f,0.5f,0.6f,0.3f,0.4f,0.8f,1,1,0.75f,0,0.3f,0.1f,0.7f,0.2f,0.5f,0.6f,1,0,1,0,1,1,1,0,0,.075f,.075f,-.075f,.05f,
        0.6f,0.1f,0.3f,0.3f};
    for(size_t i=0;i<expected.size();++i) EXPECT_NEAR(values[i],expected[i],1e-5f) << "sample " << i;
}

namespace
{
constexpr float kFrameBackground = 0.5f;

// One draw of a sheet of two frames: the blend equation (0 SrcAlpha / OneMinusSrcAlpha, 1 SrcAlpha / One, 2 One /
// OneMinusSrcAlpha, 3 One / One), two surface switches, and each frame's texel in the color sheet and in the others.
struct FramePair
{
    const char* Name;
    int Equation = 0;
    bool Hybrid = false;
    bool Grayscale = false;
    std::array<float, 4> Color[2] = {};
    std::array<float, 4> Other[2] = {};
    bool Blends = true;
};

// What the draw shows over the background, between the frames and of each frame alone.
struct FramePairPixels
{
    std::array<Mathematics::Vector3, 3> Between; // a quarter, a half and three quarters of the way
    std::array<Mathematics::Vector3, 2> Alone;
};
constexpr std::array<float, 5> kFramePositions{0.25f, 0.5f, 0.75f, 0.0f, 1.0f};

std::string Glsl(const std::array<float, 4>& value)
{
    return "vec4(" + std::to_string(value[0]) + ", " + std::to_string(value[1]) + ", " + std::to_string(value[2]) +
           ", " + std::to_string(value[3]) + ")";
}

void ReplaceAll(std::string& text, const std::string& from, const std::string& to)
{
    for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
        text.replace(at, from.size(), to);
}

// Draws each pair with the staged particle surface under `keywords`, whose textures, properties and pixel are stubs: a
// fetch returns the texel of the frame whose half of the sheet it reads.
std::vector<FramePairPixels> DrawFramePairs(IDevice& device, const std::string& keywords,
                                            const std::vector<FramePair>& pairs)
{
    std::string surface = ReadStagedShader("Surfaces/particle_surface.glsl");
    const ShaderPropertyTable table = ParseDeclaredProperties({surface, "particle_surface.glsl"});
    EXPECT_FALSE(table.Properties.empty() || table.Rejected()) << "the staged particle surface declares no property";
    std::string members, defaults;
    for (const ShaderProperty& property : table.Properties)
    {
        const std::string type = property.GlslType();
        members += "    " + type + " " + property.Name + ";\n";
        defaults += "    Props." + property.Name + " = " + type + "(" + Glsl(property.Default) + ");\n";
    }
    // A compute stage has no fragment position and no discard.
    ReplaceAll(surface, "gl_FragCoord", "vec4(0.5)");
    ReplaceAll(surface, "discard;", "return ClearSurface();");
    std::string draws;
    for (const FramePair& pair : pairs)
    {
        const bool alphaScalesColor = pair.Equation < 2;
        draws += "    g_Color = vec4[2](" + Glsl(pair.Color[0]) + ", " + Glsl(pair.Color[1]) + ");\n";
        draws += "    g_Other = vec4[2](" + Glsl(pair.Other[0]) + ", " + Glsl(pair.Other[1]) + ");\n";
        draws += "    Props.alphaScalesColor = " + std::string(alphaScalesColor ? "1.0" : "0.0") + ";\n";
        draws += "    Props.sheetBlend = " + std::string(pair.Blends ? "1.0" : "0.0") + ";\n";
        draws += "    Props.straightAlphaBlend = " + std::string(pair.Equation == 0 ? "1.0" : "0.0") + ";\n";
        draws += "    Props.hybridAlphaBlend = " + std::string(pair.Hybrid ? "1.0" : "0.0") + ";\n";
        draws += "    Props.alphaFromGrayscale = " + std::string(pair.Grayscale ? "1.0" : "0.0") + ";\n";
        for (const float position : kFramePositions)
            draws += "    Draw(" + std::to_string(pair.Equation) + ", " + std::to_string(position) + ");\n";
    }
    const std::string source = "#version 450\n#define GE_USER_PARTICLE_BUFFER\n" + keywords + R"glsl(
layout(local_size_x = 1) in;
layout(set=0,binding=0,std430) buffer Output { float values[]; } result;
const mat4 ge_invProj = mat4(1.0);
const vec4 ge_viewRanges = vec4(0.1);
#include "Includes/surface_io.glsl"
struct ProbeProperties
{
)glsl" + members + R"glsl(};
ProbeProperties Props;
struct GE_MaterialTexture { bool Color; };
const GE_MaterialTexture albedoMap = GE_MaterialTexture(true);
const GE_MaterialTexture positiveAxesMap = GE_MaterialTexture(false);
const GE_MaterialTexture negativeAxesMap = GE_MaterialTexture(false);
const GE_MaterialTexture emissionMap = GE_MaterialTexture(false);
#define GE_USER_TEXTURE(name) name
vec4 g_Color[2];
vec4 g_Other[2];
vec4 textureGrad(GE_MaterialTexture map, vec2 uv, vec2 uvPerPixelX, vec2 uvPerPixelY)
{
    int frame = uv.x < 0.5 ? 0 : 1;
    return map.Color ? g_Color[frame] : g_Other[frame];
}
#define dFdx(value) ((value) * 0.0)
#define dFdy(value) ((value) * 0.0)
#define textureSize(map, level) ivec2(16, 8)
#define texelFetch(map, texel, level) vec4(0.0)
SurfaceOutput ClearSurface()
{
    SurfaceOutput o = DefaultSurfaceOutput();
    o.baseColor = vec3(0.0);
    o.opacity = 0.0;
    return o;
}
)glsl" + surface + R"glsl(
int g_Written = 0;
void Draw(int equation, float framePosition)
{
    SurfaceInput surfaceIn;
    surfaceIn.uv0 = vec2(0.5);
    surfaceIn.normalWS = vec3(0.0, 0.0, 1.0);
    surfaceIn.vertexColor = vec4(1.0);
    surfaceIn.custom0 = vec4(1.0);
    surfaceIn.linearDepth = 10.0;
    surfaceIn.particleAnimation = vec4(0.0, framePosition, 0.0, 0.0);
    surfaceIn.particleBasis = mat3(1.0);
    surfaceIn.particleColorScale = 1.0;
    surfaceIn.particleColorFade = 1.0;
    SurfaceOutput o = EvaluateSurface(surfaceIn);
    vec3 color = o.baseColor + o.emissive;
#ifdef GE_USER_PARTICLE_LIT
    // Under a white light from a direction whose axes lie in both light maps, in every packing.
    color = o.baseColor * GE_SixWayResponse(o.particlePositive, o.particleNegative, vec3(-1.0, 1.0, -1.0)) + o.emissive;
#endif
    vec3 shown = equation < 2 ? color * o.opacity : color;
    shown += (equation == 0 || equation == 2 ? 1.0 - o.opacity : 1.0) * )glsl" +
                               std::to_string(kFrameBackground) + R"glsl(;
    for (int i = 0; i < 3; ++i)
        result.values[g_Written++] = shown[i];
}
void main()
{
)glsl" + defaults + R"glsl(    Props.sheetColumns = 2.0;
    Props.sheetFrames = 2.0;
#if defined(GE_USER_PARTICLE_EMISSION_TEXTURE) || defined(GE_USER_SIX_WAY_RGBA)
    Props.emissionIntensity = 1.0;
#endif
)glsl" + draws + "}\n";
    const size_t perPair = kFramePositions.size() * 3;
    const std::vector<float> values = ReadBackProbe(device, "ParticleFramePairs", source, pairs.size() * perPair);
    std::vector<FramePairPixels> pixels(values.size() / perPair);
    for (size_t index = 0; index < values.size(); ++index)
    {
        FramePairPixels& pair = pixels[index / perPair];
        const size_t position = index % perPair / 3;
        (position < 3 ? pair.Between[position] : pair.Alone[position - 3])[index % 3] = values[index];
    }
    return pixels;
}

// Between two frames a particle shows the crossfade of what it shows in each alone. A clear frame shows the background,
// so where the other one is no darker than it, neither is any step between them.
void ExpectCrossfades(const std::vector<FramePair>& pairs, const std::vector<FramePairPixels>& pixels)
{
    // The coverage (GE_ParticleCoverage) counts an alpha of up to 2/255 as clear, which moves a pixel by as much of the
    // light that it shows.
    constexpr float kResidue = 2.5f / 255.0f;
    ASSERT_EQ(pixels.size(), pairs.size());
    for (size_t index = 0; index < pairs.size(); ++index)
    {
        const bool clear = pairs[index].Color[0][3] == 0.0f && pairs[index].Color[1][3] == 0.0f;
        EXPECT_EQ(std::abs(pixels[index].Alone[1][0] - pixels[index].Alone[0][0]) > 0.05f, !clear)
            << pairs[index].Name << ": a frame that is not clear draws";
        for (size_t step = 0; step < 3; ++step)
            for (size_t channel = 0; channel < 3; ++channel)
            {
                const float from = pixels[index].Alone[0][channel];
                const float to = pixels[index].Alone[1][channel];
                const float way = kFramePositions[step];
                EXPECT_NEAR(pixels[index].Between[step][channel], from + (to - from) * way,
                            kResidue * std::max({from, to, 1.0f}))
                    << pairs[index].Name << ", channel " << channel << ", " << way << " of the way from " << from
                    << " to " << to;
            }
    }
}
} // namespace

TEST(ParticleShaderCompose, BetweenTwoFramesASheetShowsTheirCrossfade)
{
    auto device = CreateProbeDevice("Particle frame test");
    if (!device) GTEST_SKIP() << "No headless GPU backend";
    const std::array<float, 4> clearBlack{0, 0, 0, 0}, clearWhite{1, 1, 1, 0}, white{1, 1, 1, 1}, black{0, 0, 0, 1};
    const std::array<float, 4> ember{0.9f, 0.6f, 0.5f, 1}, haze{0.6f, 0.7f, 0.9f, 0.5f};
    const std::vector<FramePair> pairs{
        {"clear black to white", 0, false, false, {clearBlack, white}},
        {"white to clear black", 0, false, false, {white, clearBlack}},
        {"clear black to a color", 0, false, false, {clearBlack, ember}},
        {"clear white to a color", 0, false, false, {clearWhite, ember}},
        {"two colors of different alpha", 0, false, false, {haze, ember}},
        {"two clear frames", 0, false, false, {clearBlack, clearWhite}},
        {"SrcAlpha / One, clear black to a color", 1, false, false, {clearBlack, ember}},
        {"premultiplied, clear black to a color", 2, false, false, {clearBlack, ember}},
        {"One / One, clear black to a color", 3, false, false, {clearBlack, ember}},
        {"the hybrid blend, clear black to a color", 2, true, false, {clearBlack, ember}},
        {"alpha from grayscale, black to white", 0, false, true, {black, white}},
        {"alpha from grayscale, black to a color", 0, false, true, {black, ember}},
        {"the hybrid blend with alpha from grayscale", 2, true, true, {black, ember}},
    };
    const std::vector<FramePairPixels> pixels = DrawFramePairs(*device, "#define GE_USER_PARTICLE_TEXTURE\n", pairs);
    ExpectCrossfades(pairs, pixels);
    ASSERT_EQ(pixels.size(), pairs.size());
    for (size_t channel = 0; channel < 3; ++channel)
    {
        EXPECT_NEAR(pixels[0].Alone[0][channel], kFrameBackground, 1e-5f) << "a clear frame shows the background";
        EXPECT_NEAR(pixels[0].Alone[1][channel], 1.0f, 1e-5f) << "a white frame shows white";
        for (size_t index = 0; index < 5; ++index)
            for (size_t step = 0; step < 3; ++step)
                EXPECT_GE(pixels[index].Between[step][channel], kFrameBackground - 1e-5f)
                    << pairs[index].Name << " is darker than the background " << kFramePositions[step] << " of the way";
    }
}

// A sheet that does not blend its frames shows the frame that it is in until the next one begins.
TEST(ParticleShaderCompose, ASheetThatDoesNotBlendShowsItsFrameAsItIs)
{
    auto device = CreateProbeDevice("Particle single frame test");
    if (!device) GTEST_SKIP() << "No headless GPU backend";
    const std::array<float, 4> white{1, 1, 1, 1}, haze{0.6f, 0.7f, 0.9f, 0.5f};
    std::vector<FramePair> pairs{{"straight alpha", 0, false, false, {haze, white}},
                                 {"alpha from grayscale", 0, false, true, {haze, white}},
                                 {"One / One", 3, false, false, {haze, white}}};
    for (FramePair& pair : pairs)
        pair.Blends = false;
    const std::vector<FramePairPixels> pixels = DrawFramePairs(*device, "#define GE_USER_PARTICLE_TEXTURE\n", pairs);
    ASSERT_EQ(pixels.size(), pairs.size());
    for (size_t index = 0; index < pairs.size(); ++index)
        for (size_t channel = 0; channel < 3; ++channel)
        {
            EXPECT_GT(std::abs(pixels[index].Alone[1][channel] - pixels[index].Alone[0][channel]), 0.05f);
            for (size_t step = 0; step < 3; ++step)
                EXPECT_NEAR(pixels[index].Between[step][channel], pixels[index].Alone[0][channel], 1e-5f)
                    << pairs[index].Name;
        }
}

// The light maps and the emission of a frame show by the alpha that the frame draws with: the color sheet's, or that of
// the first light map in the packing that holds it.
TEST(ParticleShaderCompose, BetweenTwoFramesTheLightMapsAndTheEmissionShowTheirCrossfade)
{
    auto device = CreateProbeDevice("Particle frame map test");
    if (!device) GTEST_SKIP() << "No headless GPU backend";
    const std::array<float, 4> clearBlack{0, 0, 0, 0}, white{1, 1, 1, 1}, response{0.9f, 0.8f, 0.7f, 1};
    const std::vector<FramePair> pairs{
        {"clear to lit", 0, false, false, {clearBlack, white}, {clearBlack, response}},
        {"lit to clear", 0, false, false, {white, clearBlack}, {response, clearBlack}},
        {"SrcAlpha / One, clear to lit", 1, false, false, {clearBlack, white}, {clearBlack, response}},
    };
    const std::string textured = "#define GE_USER_PARTICLE_TEXTURE\n";
    const std::string sixWay = "#define GE_USER_PARTICLE_LIT\n#define GE_USER_SIX_WAY\n";
    const std::string emission = "#define GE_USER_PARTICLE_EMISSION_TEXTURE\n";
    const std::string packed = sixWay + "#define GE_USER_SIX_WAY_RGBA\n";
    for (const std::string& keywords :
         {textured + emission, textured + sixWay, textured + sixWay + emission, packed, packed + textured})
    {
        SCOPED_TRACE(keywords);
        const std::vector<FramePairPixels> pixels = DrawFramePairs(*device, keywords, pairs);
        ExpectCrossfades(pairs, pixels);
        ASSERT_EQ(pixels.size(), pairs.size());
        EXPECT_GT(pixels[0].Alone[1][0], kFrameBackground + 0.2f) << "the lit frame shows its light";
    }
    const std::vector<FramePair> added{
        {"One / One, a glow", 3, false, false, {clearBlack, white}, {clearBlack, response}}};
    ExpectCrossfades(added, DrawFramePairs(*device, textured + emission, added));
}
