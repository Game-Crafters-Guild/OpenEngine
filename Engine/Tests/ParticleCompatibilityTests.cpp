#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Engine/Rendering/Pipeline/Nodes/TransmissivePassNode.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "GPUFogParticles/GPUFogParticlesMaterial.h"
#include "Mathematics/Vector4.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"
#include "Particles/ParticleStack/ParticleStackDocument.h"
#include "Particles/Processors/ParticleEmitRateProcessor.h"
#include "Particles/Processors/ParticlePropertyProcessor.h"
#include "Particles/Rendering/ParticleDrawSort.h"
#include "Particles/Rendering/ParticleMaterials.h"
#include "Particles/Rendering/ParticleRenderData.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialPropertyBinding.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "StagedTestPaths.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

using namespace GameEngine;

TEST(ParticleCompatibility, RenderRecordPreservesShaderLaneOrder)
{
    Particles::ParticleRenderData record;
    record.PositionSize = {1, 2, 3, 4};
    record.VelocityAngle = {5, 6, 7, 8};
    record.Color = {9, 10, 11, 12};
    record.AxisX = {13, 14, 15, 16};
    record.AxisY = {17, 18, 19, 20};
    record.AxisZ = {21, 22, 23, 24};
    record.Animation = {25, 26, 27, 28};
    record.Metadata = {29, 30, 31, 32};
    std::array<float, 28> lanes{};
    std::memcpy(lanes.data(), &record, sizeof(lanes));
    for (size_t index = 0; index < lanes.size(); ++index)
        EXPECT_FLOAT_EQ(lanes[index], static_cast<float>(index + 1));
    std::array<uint32_t, 4> metadata{};
    std::memcpy(metadata.data(), reinterpret_cast<const unsigned char*>(&record) + sizeof(lanes), sizeof(metadata));
    EXPECT_EQ(metadata, (std::array<uint32_t, 4>{29, 30, 31, 32}));
}

TEST(ParticleCompatibility, RenderRecordDefaultsKeepIdentityBasisAndZeroPayload)
{
    const Particles::ParticleRenderData record;
    EXPECT_FLOAT_EQ(record.AxisX.x, 1.0f);
    EXPECT_FLOAT_EQ(record.AxisY.y, 1.0f);
    EXPECT_FLOAT_EQ(record.AxisZ.z, 1.0f);
    for (int lane = 0; lane < 4; ++lane)
    {
        EXPECT_FLOAT_EQ(record.PositionSize[lane], 0.0f);
        EXPECT_FLOAT_EQ(record.VelocityAngle[lane], 0.0f);
        EXPECT_FLOAT_EQ(record.Color[lane], 0.0f);
        EXPECT_FLOAT_EQ(record.Animation[lane], 0.0f);
        EXPECT_EQ(record.Metadata[lane], 0u);
        EXPECT_FLOAT_EQ(record.AxisX[lane], lane == 0 ? 1.0f : 0.0f);
        EXPECT_FLOAT_EQ(record.AxisY[lane], lane == 1 ? 1.0f : 0.0f);
        EXPECT_FLOAT_EQ(record.AxisZ[lane], lane == 2 ? 1.0f : 0.0f);
    }
}

TEST(ParticleCompatibility, CollisionEventBufferIsOptInAndBounded)
{
    Components::ParticleCollisionEventsBuffer buffer{};
    Components::ParticleCollisionEvent event{};
    const ECS::EntityHandle emitter(42, 1);
    event.Emitter = emitter;
    event.ParticleId = 7u;
    event.Position.Y = -4.0;
    event.Normal[1] = 1.0f;
    event.Velocity[1] = -3.0f;
    event.Speed = 3.0f;

    EXPECT_TRUE(buffer.Push(event));
    ASSERT_EQ(buffer.Count, 1u);
    EXPECT_EQ(buffer.Events[0].Emitter, emitter);
    EXPECT_EQ(buffer.Events[0].ParticleId, 7u);
    EXPECT_DOUBLE_EQ(buffer.Events[0].Position.Y, -4.0);

    buffer.Clear();
    EXPECT_EQ(buffer.Count, 0u);

    for (uint32 i = 0; i < Components::ParticleCollisionEventsBuffer::kMaxEvents; ++i)
        EXPECT_TRUE(buffer.Push(event));
    EXPECT_FALSE(buffer.Push(event));
    EXPECT_EQ(buffer.Count, Components::ParticleCollisionEventsBuffer::kMaxEvents);
}

// Without a material asset the particles draw the procedural smoke: the fog layers, untinted.
TEST(ParticleCompatibility, RenderMaterialWithoutASourceDrawsTheProceduralSmoke)
{
    const auto material = Particles::BuildParticleRenderMaterialDocument(Components::ParticleRenderer{}, nullptr, nullptr);
    EXPECT_EQ(material.surfaceShader, "Surfaces/particle_surface.glsl");
    EXPECT_EQ(std::get<std::vector<float>>(material.properties.at("baseColor")), (std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f}));
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at(std::string(GPUFogParticles::kSimpleNoiseScale))), 24.0f);
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at(std::string(GPUFogParticles::kRadialMaskPower))), 1.35f);
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at(std::string(GPUFogParticles::kEdgeSoftness))), 0.22f);
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at(std::string(GPUFogParticles::kSurfaceDepthFade))), 0.66f);
}

namespace
{
// What decides the shader program a particle material compiles to.
std::string ProgramShape(const MaterialDocument& material)
{
    std::string shape = material.surfaceShader + "|" + material.vertexModifier + "|" + material.lightingModel + "|" +
                        std::to_string(static_cast<int>(material.alphaMode)) + "|" +
                        std::to_string(material.doubleSided) + "|" + std::to_string(material.zWrite.value_or(true));
    for (const auto& keyword : material.keywords)
        shape += "|" + keyword;
    return shape;
}
} // namespace

// The variant cook cooks ParticleRenderMaterialShapes; every material extraction builds, whatever the
// renderer's settings and source material, needs one of those programs.
TEST(ParticleCompatibility, EveryRenderMaterialCompilesToACookedShape)
{
    std::vector<std::string> cooked;
    for (const auto& shape : Particles::ParticleRenderMaterialShapes())
        cooked.push_back(ProgramShape(shape));
    ASSERT_EQ(cooked.size(), 20u);

    MaterialDocument source;
    source.keywords = {"SOURCE_KEYWORD"};
    source.lightingModel = "StandardPBR";
    source.textures["albedoMap"] = GUID::Generate().ToString();
    source.textures["wingMaskMap"] = GUID::Generate().ToString();
    const GUID map = GUID::Generate();
    const std::array<const MaterialDocument*, 2> sources = {nullptr, &source};
    uint32 checked = 0;
    for (const auto lighting : {Components::ParticleLightingMode::Unlit, Components::ParticleLightingMode::Lit})
        for (const auto packing : {Particles::ParticleSheetPacking::SignedAxes,
                                   Particles::ParticleSheetPacking::RightTopBackRgba,
                                   Particles::ParticleSheetPacking::TopLeftRightBottomBackFront})
            for (uint32 maps = 0; maps < 64; ++maps)
                for (const MaterialDocument* from : sources)
                {
                    Components::ParticleRenderer renderer;
                    renderer.Lighting = lighting;
                    Particles::ParticleSheet sheet;
                    sheet.Packing = packing;
                    if (maps & 1u)
                        renderer.Texture.Set(map);
                    if (maps & 2u)
                        renderer.EmissionTexture.Set(map);
                    if (maps & 4u)
                        sheet.LightMapA = map;
                    if (maps & 8u)
                        sheet.LightMapB = map;
                    if (maps & 16u)
                        sheet.Color = map;
                    renderer.Columns = 1u + maps;
                    renderer.EmissionIntensity = static_cast<float>(maps);
                    const Particles::ParticleSheet* withSheet = (maps & 32u) ? &sheet : nullptr;
                    const std::string shape =
                        ProgramShape(Particles::BuildParticleRenderMaterialDocument(renderer, withSheet, from));
                    EXPECT_NE(std::find(cooked.begin(), cooked.end(), shape), cooked.end()) << shape;
                    ++checked;
                }
    EXPECT_EQ(checked, 2u * 3u * 64u * 2u);
}

// The variant cook cooks each shape with ParticleRenderVariants and their SkyLightSphere and
// SkyLightFlatHeight twins (ExpandSkyLightVariants), so the set must hold every other variant the renderer asks for: the base registration, and the late transparent pass over the particle commands'
// keywords on the sprite's layout and a mesh particle's. The pass takes kLateTransparentKeywords of its
// pipeline's TransmissiveRender keywords; the shipped nodes carry ForwardPlus, Instanced and Shadows,
// with IBL (Assets ForwardPlus, the web library's Web) and without (the web smoke and DDGI projects).
// ForwardPlus, whose graph has the height fog, the volumetric fog and the volumetric clouds, adds the
// keywords a view with any of them active draws with (HeightFogPassKeyword, VolumetricFogPassKeyword,
// VolumetricCloudsPassKeyword).
TEST(ParticleCompatibility, TheRequestSetCoversEveryVariantTheRendererDraws)
{
    using Rendering::MaterialKeyword;
    using Rendering::VertexAttributeFlags;
    using Engine::Renderer::Pipeline::Nodes::TransmissivePassNode;
    const auto sprite = Engine::Renderer::PrimitiveGenerator::GeneratePlaneSpriteUv();
    for (const auto& vertex : sprite.Vertices)
        EXPECT_TRUE(vertex.Tangent[0] != 0.0f || vertex.Tangent[1] != 0.0f || vertex.Tangent[2] != 0.0f)
            << "the sprite's layout is StandardMeshWithTangent only while every vertex carries a tangent";

    std::vector<std::pair<MaterialKeyword, VertexAttributeFlags>> reached = {
        {MaterialKeyword::None, VertexAttributeFlags::StandardMesh}};
    const MaterialKeyword node = MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows;
    const MaterialKeyword ibl = node | MaterialKeyword::IBL;
    for (const MaterialKeyword transmissive : {node, ibl})
        for (const VertexAttributeFlags layout :
             {VertexAttributeFlags::StandardMesh, VertexAttributeFlags::StandardMeshWithTangent})
            reached.push_back(
                {(transmissive & TransmissivePassNode::kLateTransparentKeywords) | Particles::kParticleDrawKeywords, layout});
    for (const MaterialKeyword fog : {MaterialKeyword::HeightFog, MaterialKeyword::VolumetricFog,
                                      MaterialKeyword::HeightFog | MaterialKeyword::VolumetricFog,
                                      MaterialKeyword::VolumetricClouds,
                                      MaterialKeyword::HeightFog | MaterialKeyword::VolumetricClouds,
                                      MaterialKeyword::VolumetricFog | MaterialKeyword::VolumetricClouds,
                                      MaterialKeyword::HeightFog | MaterialKeyword::VolumetricFog |
                                          MaterialKeyword::VolumetricClouds})
        for (const VertexAttributeFlags layout :
             {VertexAttributeFlags::StandardMesh, VertexAttributeFlags::StandardMeshWithTangent})
            reached.push_back({(ibl & TransmissivePassNode::kLateTransparentKeywords) | fog |
                                   Particles::kParticleDrawKeywords,
                               layout});
    // A view that resolves with TAA draws each late transparent variant with the reactive mask
    // (ContributeReactiveMaskTarget).
    const size_t lateRows = reached.size();
    for (size_t row = 1; row < lateRows; ++row)
        reached.push_back({reached[row].first | MaterialKeyword::ReactiveMask, reached[row].second});

    const auto variants = Particles::ParticleRenderVariants();
    for (const auto& [keywords, layout] : reached)
        EXPECT_TRUE(std::any_of(variants.begin(), variants.end(), [&](const Particles::ParticleRenderVariant& variant)
                                { return variant.PassKeywords == keywords && variant.VertexFlags == layout; }))
            << "keywords " << static_cast<uint64_t>(keywords) << ", layout " << static_cast<uint32_t>(layout);
    EXPECT_EQ(variants.size(), reached.size()) << "the set cooks a variant the renderer never draws";
}

TEST(ParticleCompatibility, RenderMaterialPreservesSourceValuesButOwnsParticlePipeline)
{
    const Components::ParticleRenderer renderer;
    MaterialDocument source;
    source.properties["customValue"] = 4.0f;
    source.textures["albedoMap"] = "source-texture";
    source.vertexModifier = "other.glsl";
    source.customVertexShader = true;
    source.surfaceGraph = "other-graph";
    const auto material = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, &source);
    EXPECT_EQ(material.vertexModifier, "Particles/particle_vertex.glsl");
    EXPECT_EQ(material.surfaceShader, "Surfaces/particle_surface.glsl");
    EXPECT_TRUE(material.surfaceGraph.empty());
    EXPECT_FALSE(material.customVertexShader);
    EXPECT_EQ(material.alphaMode, MaterialAlphaMode::Blend);
    ASSERT_TRUE(material.zWrite.has_value());
    EXPECT_FALSE(*material.zWrite);
    EXPECT_TRUE(material.doubleSided);
    EXPECT_EQ(material.lightingModel, "Unlit");
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at("customValue")), 4.0f);
    EXPECT_EQ(material.textures.at("albedoMap"), "source-texture");
    EXPECT_EQ(material.keywords, (std::vector<std::string>{"PARTICLE_BUFFER", "PARTICLE_TEXTURE"}));
}

// An empty albedoMap names no texture. As a sheet it would sample the slot's default white over the whole quad, so
// the particle keeps the procedural shape.
TEST(ParticleCompatibility, AnEmptyAlbedoKeyIsNoTextureSheet)
{
    MaterialDocument source;
    source.textures["albedoMap"] = "";
    const auto material = Particles::BuildParticleRenderMaterialDocument(Components::ParticleRenderer{}, nullptr, &source);
    EXPECT_EQ(std::count(material.keywords.begin(), material.keywords.end(), "PARTICLE_TEXTURE"), 0);
}

// A source material can name texture keys of another surface. The extraction resolves the particle surface's keys
// from the mounted shader roots, here the staged engine shaders as the editor source's Shaders folder. With those
// keys the document keeps only declared keys, so the material logs no unknown-key warning.
TEST(ParticleCompatibility, AMaterialOfAnotherSurfaceKeepsOnlyTheParticleSurfaceKeys)
{
    MaterialDocument source;
    source.textures["albedoMap"] = GUID::Generate().ToString();
    source.textures["normalMap"] = GUID::Generate().ToString();
    source.textures["metallicRoughnessMap"] = GUID::Generate().ToString();
    const auto slots = Rendering::ShaderComposer::ResolveTextureSlotsOfFile(TestPaths::StagedRenderingShadersDir() /
                                                                            Particles::kParticleSurfaceShader);
    ASSERT_TRUE(slots && slots->HasDeclarations);
    std::vector<std::string> declared;
    for (const auto& [name, ordinal] : slots->DeclaredSlots)
        declared.push_back(name);
    std::vector<std::string> foreign;
    for (const auto& [key, value] : source.textures)
        if (std::find(declared.begin(), declared.end(), key) == declared.end())
            foreign.push_back(key);
    std::ranges::sort(foreign);
    ASSERT_EQ(foreign, (std::vector<std::string>{"metallicRoughnessMap", "normalMap"}));

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize());
    AssetSourceDesc editor;
    editor.Alias = std::string(kAssetSourceAliasEditor);
    editor.Root = TestPaths::StagedRenderingShadersDir().parent_path();
    editor.RequiresScan = false;
    editor.RegisterFileWatcher = false;
    ASSERT_TRUE(assets.RegisterSource(editor));
    const std::vector<std::string> keys = Particles::ParticleSurfaceTextureKeys(assets);
    EXPECT_EQ(keys, declared);

    const auto material =
        Particles::BuildParticleRenderMaterialDocument(Components::ParticleRenderer{}, nullptr, &source, keys);
    EXPECT_TRUE(material.textures.contains("albedoMap")) << "positive control: a declared key stays";
    for (const auto& [key, value] : material.textures)
        EXPECT_NE(std::find(declared.begin(), declared.end(), key), declared.end()) << key;
}

// The extraction asks for the surface's keys at each rebuild of an emitter's material. They are read from the shader
// roots once and kept until the mounted sources change: a moved Shaders folder is not seen until a source registers.
TEST(ParticleCompatibility, TheSurfaceKeysAreReadAgainOnlyWhenTheMountedSourcesChange)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("ParticleSurfaceKeys-" + GUID::Generate().ToString());
    fs::create_directories(root);
    fs::copy(TestPaths::StagedRenderingShadersDir(), root / "Shaders", fs::copy_options::recursive);

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize());
    AssetSourceDesc editor;
    editor.Alias = std::string(kAssetSourceAliasEditor);
    editor.Root = root;
    editor.RequiresScan = false;
    editor.RegisterFileWatcher = false;
    ASSERT_TRUE(assets.RegisterSource(editor));
    const std::vector<std::string> keys = Particles::ParticleSurfaceTextureKeys(assets);
    EXPECT_EQ(keys.size(), 5u);

    fs::rename(root / "Shaders", root / "Moved");
    EXPECT_EQ(Particles::ParticleSurfaceTextureKeys(assets), keys);

    AssetSourceDesc other = editor;
    other.Alias = "other";
    ASSERT_TRUE(assets.RegisterSource(other));
    EXPECT_TRUE(Particles::ParticleSurfaceTextureKeys(assets).empty());

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A Lit renderer with a ready sheet takes the sheet's light maps, packing keyword, contrast, color sheet and grid
// (clamped as the renderer's own grid is) in place of the renderer's texture and grid.
TEST(ParticleCompatibility, ALitRendererWithASheetTakesItsLightMapsPackingAndCells)
{
    Components::ParticleRenderer renderer;
    renderer.Lighting = Components::ParticleLightingMode::Lit;
    renderer.Texture.Set(GUID::Generate());
    renderer.Columns = 8;
    Particles::ParticleSheet sheet;
    sheet.Packing = Particles::ParticleSheetPacking::RightTopBackRgba;
    sheet.LightMapA = GUID::Generate();
    sheet.LightMapB = GUID::Generate();
    sheet.Color = GUID::Generate();
    sheet.Columns = 0;
    sheet.Rows = 300;
    sheet.FrameCount = 1000;
    sheet.Contrast = 1.5f;
    const auto material = Particles::BuildParticleRenderMaterialDocument(renderer, &sheet, nullptr);
    EXPECT_EQ(material.keywords, (std::vector<std::string>{"PARTICLE_BUFFER", "PARTICLE_TEXTURE", "PARTICLE_LIT",
                                                           "SIX_WAY", "SIX_WAY_RGBA"}));
    EXPECT_EQ(material.textures.at("positiveAxesMap"), sheet.LightMapA.ToString());
    EXPECT_EQ(material.textures.at("negativeAxesMap"), sheet.LightMapB.ToString());
    EXPECT_EQ(material.textures.at("albedoMap"), sheet.Color.ToString());
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at("sixWayStrength")), 1.5f);
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at("sheetColumns")), 1.0f);
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at("sheetRows")), 256.0f);
    EXPECT_FLOAT_EQ(std::get<float>(material.properties.at("sheetFrames")), 256.0f);
}

// A Lit renderer with no sheet, or with a sheet whose light maps do not both resolve, is lit the same from every
// side: no SIX_WAY program and no light map. Unlit ignores the sheet whole.
TEST(ParticleCompatibility, ALitRendererWithoutLightMapsCompilesNoSixWay)
{
    Components::ParticleRenderer renderer;
    renderer.Lighting = Components::ParticleLightingMode::Lit;
    const auto noSheet = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, nullptr);
    Particles::ParticleSheet oneMap;
    oneMap.LightMapA = GUID::Generate();
    oneMap.Contrast = 2.0f;
    const auto halfSheet = Particles::BuildParticleRenderMaterialDocument(renderer, &oneMap, nullptr);
    for (const auto* material : {&noSheet, &halfSheet})
    {
        EXPECT_EQ(material->keywords, (std::vector<std::string>{"PARTICLE_BUFFER", "PARTICLE_LIT"}));
        EXPECT_FALSE(material->textures.contains("positiveAxesMap"));
        EXPECT_FLOAT_EQ(std::get<float>(material->properties.at("sixWayStrength")), 1.0f);
    }

    renderer.Lighting = Components::ParticleLightingMode::Unlit;
    renderer.Columns = 3;
    oneMap.LightMapB = GUID::Generate();
    oneMap.Columns = 5;
    const auto unlit = Particles::BuildParticleRenderMaterialDocument(renderer, &oneMap, nullptr);
    EXPECT_EQ(unlit.keywords, (std::vector<std::string>{"PARTICLE_BUFFER"}));
    EXPECT_FLOAT_EQ(std::get<float>(unlit.properties.at("sheetColumns")), 3.0f);
}

// Blend Frames asks for a second, blending fetch per fragment; a sheet of one frame has nothing to
// blend, so its material turns the blend off and the surface takes one fetch.
TEST(ParticleCompatibility, AOneFrameSheetDoesNotBlendFrames)
{
    Components::ParticleRenderer renderer;
    renderer.Texture.Set(GUID::Generate());
    renderer.BlendFrames = true;
    const auto single = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, nullptr);
    EXPECT_FLOAT_EQ(std::get<float>(single.properties.at("sheetBlend")), 0.0f);
    renderer.Columns = 2;
    renderer.Rows = 2;
    const auto sheet = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, nullptr);
    EXPECT_FLOAT_EQ(std::get<float>(sheet.properties.at("sheetBlend")), 1.0f);
    renderer.FrameCount = 1;
    const auto oneFrameOfFour = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, nullptr);
    EXPECT_FLOAT_EQ(std::get<float>(oneFrameOfFour.properties.at("sheetBlend")), 0.0f);
}

// Under the default straight-alpha blend a fragment of opacity 0 changes nothing and the surface
// discards it unshaded; an authored blend such as additive draws at opacity 0, so it keeps them.
TEST(ParticleCompatibility, OnlyAStraightAlphaBlendDiscardsTransparentFragments)
{
    const Components::ParticleRenderer renderer;
    const auto procedural = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, nullptr);
    EXPECT_FLOAT_EQ(std::get<float>(procedural.properties.at("straightAlphaBlend")), 1.0f);
    MaterialDocument additive;
    additive.blend = MaterialBlendState{.SrcColorFactor = MaterialBlendFactor::One,
                                        .DstColorFactor = MaterialBlendFactor::One};
    const auto added = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, &additive);
    EXPECT_FLOAT_EQ(std::get<float>(added.properties.at("straightAlphaBlend")), 0.0f);
}

// The properties that the staged particle surface declares.
static Rendering::ShaderPropertyTable StagedParticleSurfaceProperties()
{
    std::ifstream file(TestPaths::StagedRenderingShadersDir() / Particles::kParticleSurfaceShader, std::ios::binary);
    const std::string surface{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    return Rendering::ParseDeclaredProperties({surface, std::string(Particles::kParticleSurfaceShader)});
}

// Two frames of a sheet give their color by their alpha exactly where the blend scales the color by the alpha.
TEST(ParticleCompatibility, TheMaterialSaysWhetherItsBlendScalesTheColorByTheAlpha)
{
    using Factor = MaterialBlendFactor;
    const auto scales = [](const std::optional<MaterialBlendState>& blend)
    {
        MaterialDocument source;
        source.blend = blend;
        const auto material = Particles::BuildParticleRenderMaterialDocument(Components::ParticleRenderer{}, nullptr, &source);
        return std::get<float>(material.properties.at("alphaScalesColor"));
    };
    EXPECT_EQ(scales(std::nullopt), 1.0f) << "straight alpha";
    EXPECT_EQ(scales(MaterialBlendState{.SrcColorFactor = Factor::SrcAlpha, .DstColorFactor = Factor::One}), 1.0f)
        << "SrcAlpha / One";
    EXPECT_EQ(scales(MaterialBlendState{.SrcColorFactor = Factor::One, .DstColorFactor = Factor::OneMinusSrcAlpha}),
              0.0f)
        << "premultiplied";
    EXPECT_EQ(scales(MaterialBlendState{.SrcColorFactor = Factor::One, .DstColorFactor = Factor::One}), 0.0f)
        << "One / One";
    EXPECT_EQ(scales(MaterialBlendState{.SrcColorFactor = Factor::DstColor, .DstColorFactor = Factor::Zero}), 0.0f)
        << "multiply DstColor / Zero";
    EXPECT_EQ(scales(MaterialBlendState{.SrcColorFactor = Factor::SrcAlpha, .DstColorFactor = Factor::One,
                                        .ColorOp = MaterialBlendOp::Max}),
              0.0f)
        << "Max takes no factor";
    EXPECT_NE(StagedParticleSurfaceProperties().Find("alphaScalesColor"), nullptr)
        << "the surface does not declare the constant";
}

// The document after a save and a load of its material file.
static MaterialDocument SavedAndLoaded(const MaterialDocument& document)
{
    const std::string saved = SerializeMaterialDocument(document).dump();
    MaterialAsset loaded(GUID::Generate(), "Flame.material");
    EXPECT_TRUE(loaded.LoadFromData({reinterpret_cast<const uint8*>(saved.data()), saved.size()}));
    return loaded.GetDocument();
}

// The exposure weight that a particle of `lighting` with the material `source` (or none) draws with.
static float DrawnExposureWeight(const Rendering::ShaderProperty& weight, Components::ParticleLightingMode lighting,
                                 const MaterialDocument* source)
{
    Components::ParticleRenderer renderer;
    renderer.Lighting = lighting;
    Mathematics::Vector4 value;
    Rendering::ReadDeclaredValue(Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, source).properties,
                                 weight, value);
    return value[0];
}

// The particle surface declares the weight under the name, range and default of a standard surface's row.
TEST(ParticleCompatibility, TheParticleSurfaceDeclaresTheExposureWeightOfEveryMaterial)
{
    const Rendering::ShaderPropertyTable table = StagedParticleSurfaceProperties();
    ASSERT_FALSE(table.Rejected());
    const Rendering::ShaderProperty* weight = table.Find("emissiveExposureWeight");
    ASSERT_NE(weight, nullptr) << "the particle surface does not declare the exposure weight";
    EXPECT_EQ(weight->Default[0], kDefaultEmissiveExposureWeight);
    EXPECT_EQ(weight->DisplayName, Rendering::MaterialPropertyBinding::PropertyKeyLabel("emissiveExposureWeight"))
        << "the particle row takes the name of the standard surface's row";
    EXPECT_TRUE(weight->HasRange && weight->RangeMin == 0.0f && weight->RangeMax == 1.0f);
}

// An unlit particle keeps one screen brightness (weight 0) until an Unlit material authors the weight. The 1 that
// the load fills into a StandardPBR material is no authored weight.
TEST(ParticleCompatibility, AnUnlitParticleTakesOnlyTheExposureWeightThatAnUnlitMaterialAuthors)
{
    using Components::ParticleLightingMode;
    const Rendering::ShaderPropertyTable table = StagedParticleSurfaceProperties();
    const Rendering::ShaderProperty* weight = table.Find("emissiveExposureWeight");
    ASSERT_NE(weight, nullptr) << "the particle surface does not declare the exposure weight";

    EXPECT_EQ(DrawnExposureWeight(*weight, ParticleLightingMode::Unlit, nullptr), 0.0f) << "the built-in smoke";
    const MaterialDocument standard = SavedAndLoaded(MaterialDocument::CreateDefaultPBR("Flame"));
    EXPECT_EQ(DrawnExposureWeight(*weight, ParticleLightingMode::Unlit, &standard), 0.0f) << "a new material";
    MaterialDocument unlit = MaterialDocument::CreateUnlitTextured("Flame");
    const MaterialDocument unauthored = SavedAndLoaded(unlit);
    EXPECT_EQ(DrawnExposureWeight(*weight, ParticleLightingMode::Unlit, &unauthored), 0.0f) << "an Unlit material";
    for (const float authored : {0.25f, 1.0f})
    {
        unlit.properties["emissiveExposureWeight"] = authored;
        const MaterialDocument loaded = SavedAndLoaded(unlit);
        EXPECT_EQ(DrawnExposureWeight(*weight, ParticleLightingMode::Unlit, &loaded), authored);
    }
}

// A lit particle's emission is scene light (weight 1) until its material authors the weight.
TEST(ParticleCompatibility, ALitParticleTakesTheExposureWeightOfItsMaterial)
{
    using Components::ParticleLightingMode;
    const Rendering::ShaderPropertyTable table = StagedParticleSurfaceProperties();
    const Rendering::ShaderProperty* weight = table.Find("emissiveExposureWeight");
    ASSERT_NE(weight, nullptr) << "the particle surface does not declare the exposure weight";

    EXPECT_EQ(DrawnExposureWeight(*weight, ParticleLightingMode::Lit, nullptr), kDefaultEmissiveExposureWeight);
    const MaterialDocument unauthored = SavedAndLoaded(MaterialDocument::CreateUnlitTextured("Ember"));
    EXPECT_EQ(DrawnExposureWeight(*weight, ParticleLightingMode::Lit, &unauthored), kDefaultEmissiveExposureWeight);
    MaterialDocument standard = MaterialDocument::CreateDefaultPBR("Ember");
    standard.properties["emissiveExposureWeight"] = 0.25f;
    const MaterialDocument authored = SavedAndLoaded(standard);
    EXPECT_EQ(DrawnExposureWeight(*weight, ParticleLightingMode::Lit, &authored), 0.25f);
}

// The material carries the power of the near fade its colour takes beyond what its alpha gives it, from
// the whole blend: 0 for straight alpha and for every blend that is not Add with a destination of One or
// OneMinusSrcAlpha (multiply among them), 1 for premultiplied and SrcAlpha / One, 2 for One / One.
static float NearFadeColorExponentFor(const MaterialBlendState& blend)
{
    const Components::ParticleRenderer renderer;
    MaterialDocument source;
    source.blend = blend;
    const auto material = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, &source);
    return std::get<float>(material.properties.at("nearFadeColorExponent"));
}

TEST(ParticleCompatibility, TheMaterialDerivesTheColourFadeFromItsBlend)
{
    using Factor = MaterialBlendFactor;
    const auto exponent = NearFadeColorExponentFor;
    const Components::ParticleRenderer renderer;
    const auto straight = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, nullptr);
    EXPECT_FLOAT_EQ(std::get<float>(straight.properties.at("nearFadeColorExponent")), 0.0f) << "straight alpha";
    EXPECT_FLOAT_EQ(exponent({.SrcColorFactor = Factor::One, .DstColorFactor = Factor::OneMinusSrcAlpha}), 1.0f)
        << "premultiplied";
    EXPECT_FLOAT_EQ(exponent({.SrcColorFactor = Factor::SrcAlpha, .DstColorFactor = Factor::One}), 1.0f)
        << "SrcAlpha / One";
    EXPECT_FLOAT_EQ(exponent({.SrcColorFactor = Factor::One, .DstColorFactor = Factor::One}), 2.0f) << "One / One";
    EXPECT_FLOAT_EQ(exponent({.SrcColorFactor = Factor::DstColor, .DstColorFactor = Factor::Zero}), 0.0f)
        << "multiply DstColor / Zero";
    EXPECT_FLOAT_EQ(exponent({.SrcColorFactor = Factor::Zero, .DstColorFactor = Factor::SrcColor}), 0.0f)
        << "multiply Zero / SrcColor";
    EXPECT_FLOAT_EQ(exponent({.SrcColorFactor = Factor::One, .DstColorFactor = Factor::One, .ColorOp = MaterialBlendOp::Min}), 0.0f)
        << "Min";
}

// The material carries how the vertex stage holds a sprite thinner than a pixel, from the whole blend: 1 where the
// alpha carries the light (straight alpha, SrcAlpha / One), 2 where the colour also does (premultiplied,
// One / One), 0 for every other blend (multiply and Min among them).
TEST(ParticleCompatibility, TheMaterialDerivesTheSubpixelHoldFromItsBlend)
{
    using Factor = MaterialBlendFactor;
    const Components::ParticleRenderer renderer;
    const auto hold = [&renderer](const std::optional<MaterialBlendState>& blend)
    {
        MaterialDocument source;
        source.blend = blend;
        const auto material = Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, &source);
        return std::get<float>(material.properties.at("subpixelHold"));
    };
    EXPECT_FLOAT_EQ(hold(std::nullopt), 1.0f) << "straight alpha";
    EXPECT_FLOAT_EQ(hold(MaterialBlendState{.SrcColorFactor = Factor::SrcAlpha, .DstColorFactor = Factor::One}), 1.0f)
        << "SrcAlpha / One";
    EXPECT_FLOAT_EQ(hold(MaterialBlendState{.SrcColorFactor = Factor::One, .DstColorFactor = Factor::OneMinusSrcAlpha}),
                    2.0f)
        << "premultiplied";
    EXPECT_FLOAT_EQ(hold(MaterialBlendState{.SrcColorFactor = Factor::One, .DstColorFactor = Factor::One}), 2.0f)
        << "One / One";
    EXPECT_FLOAT_EQ(hold(MaterialBlendState{.SrcColorFactor = Factor::DstColor, .DstColorFactor = Factor::Zero}), 0.0f)
        << "multiply DstColor / Zero";
    EXPECT_FLOAT_EQ(hold(MaterialBlendState{.SrcColorFactor = Factor::One, .DstColorFactor = Factor::One,
                                            .ColorOp = MaterialBlendOp::Min}),
                    0.0f)
        << "Min";
}

namespace
{
// What the sort of a view reads of one record.
struct ViewRecord
{
    float Depth = 0.0f;
    Particles::ParticleDrawTie Tie;
};

// The indices of `records` in the order that a view draws them, and how many comparisons its sort made.
std::vector<uint32> DrawOrderOf(std::span<const ViewRecord> records, uint32& comparisons)
{
    std::vector<KeyedIndex> entries;
    std::vector<Particles::ParticleDrawTie> ties;
    for (const ViewRecord& record : records)
    {
        entries.push_back({.Key = Particles::DrawDepthKey(record.Depth), .Index = static_cast<uint32>(ties.size())});
        ties.push_back(record.Tie);
    }
    std::vector<KeyedIndex> scratch(entries.size());
    comparisons = Particles::SortRecords(entries, scratch, ties);
    std::vector<uint32> order;
    for (const KeyedIndex& entry : entries)
        order.push_back(entry.Index);
    return order;
}

// Whether record `a` draws before record `b`: the rule that a view's order follows for each pair of its records.
bool DrawsBefore(std::span<const ViewRecord> records, uint32 a, uint32 b)
{
    using Components::ParticleDrawOrder;
    const ViewRecord& left = records[a];
    const ViewRecord& right = records[b];
    if (left.Depth != right.Depth)
        return left.Depth > right.Depth;
    if (left.Tie.Emitter != right.Tie.Emitter)
        return left.Tie.Emitter < right.Tie.Emitter;
    if (left.Tie.Order == ParticleDrawOrder::Lifetime && left.Tie.Age != right.Tie.Age)
        return left.Tie.Age < right.Tie.Age;
    if (left.Tie.Order == ParticleDrawOrder::ReverseLifetime && left.Tie.Age != right.Tie.Age)
        return left.Tie.Age > right.Tie.Age;
    if (left.Tie.SpawnIndex != right.Tie.SpawnIndex)
        return left.Tie.SpawnIndex < right.Tie.SpawnIndex;
    return a < b;
}
} // namespace

// Blended particles composite back to front: whatever the order, the farther draws first; one
// emitter's particles at one depth draw in the order named.
TEST(ParticleCompatibility, TheFartherParticleDrawsFirstInEveryOrder)
{
    using Components::ParticleDrawOrder;
    using Order = std::vector<uint32>;
    uint32 comparisons = 0;
    for (const auto order : {ParticleDrawOrder::Spawn, ParticleDrawOrder::Lifetime, ParticleDrawOrder::ReverseLifetime,
                             ParticleDrawOrder::ViewDepth})
    {
        const ViewRecord near{3.0f, {.Emitter = 1, .Order = order, .Age = 0.9f, .SpawnIndex = 1}};
        const ViewRecord far{9.0f, {.Emitter = 2, .Order = order, .Age = 0.1f, .SpawnIndex = 5}};
        EXPECT_EQ(DrawOrderOf(std::array{near, far}, comparisons), (Order{1, 0})) << static_cast<int>(order);
    }
    ViewRecord older{5.0f, {.Emitter = 1, .Order = ParticleDrawOrder::Spawn, .Age = 0.8f, .SpawnIndex = 1}};
    ViewRecord newer{5.0f, {.Emitter = 1, .Order = ParticleDrawOrder::Spawn, .Age = 0.2f, .SpawnIndex = 2}};
    EXPECT_EQ(DrawOrderOf(std::array{newer, older}, comparisons), (Order{1, 0})) << "Spawn: the newest draws on top";
    older.Tie.Order = newer.Tie.Order = ParticleDrawOrder::Lifetime;
    EXPECT_EQ(DrawOrderOf(std::array{older, newer}, comparisons), (Order{1, 0})) << "Lifetime: the oldest draws on top";
    older.Tie.Order = newer.Tie.Order = ParticleDrawOrder::ReverseLifetime;
    EXPECT_EQ(DrawOrderOf(std::array{newer, older}, comparisons), (Order{1, 0})) << "ReverseLifetime: the youngest on top";
}

// A view's order is the one that comparing each pair of its records gives, in every draw order and for depths that all
// differ, that repeat, that are negative or infinite, and for zeros of both signs. Depths that all differ take no
// comparison. A record whose depth is not a number leaves the order of the other records as it is.
TEST(ParticleCompatibility, AViewDrawsItsRecordsInTheOrderOfComparingEachPair)
{
    constexpr float kInfinity = std::numeric_limits<float>::infinity();
    enum class Depths { AllDiffer, Repeat, Special, WithNaN };
    std::mt19937 random(7u);
    std::uniform_real_distribution<float> anyDepth(-50.0f, 50.0f);
    const std::array special{-kInfinity, -3.0f, -0.0f, 0.0f, 3.0f, kInfinity};
    for (const Depths depths : {Depths::AllDiffer, Depths::Repeat, Depths::Special, Depths::WithNaN})
        for (const uint32 count : {1u, 40u, 600u})
        {
            SCOPED_TRACE("depths " + std::to_string(static_cast<int>(depths)) + ", " + std::to_string(count) + " records");
            std::vector<ViewRecord> records(count);
            for (ViewRecord& record : records)
            {
                record.Depth = depths == Depths::Repeat    ? static_cast<float>(random() % 3u)
                               : depths == Depths::Special ? special[random() % special.size()]
                                                           : anyDepth(random);
                if (depths == Depths::WithNaN && random() % 4u == 0u)
                    record.Depth = std::copysign(std::numeric_limits<float>::quiet_NaN(), anyDepth(random));
                // Few distinct values, so that many records tie on each field and many on every field.
                record.Tie.Emitter = 1u + random() % 4u;
                record.Tie.Order = static_cast<Components::ParticleDrawOrder>(record.Tie.Emitter - 1u);
                record.Tie.Age = 0.25f * static_cast<float>(random() % 2u);
                record.Tie.SpawnIndex = random() % 4u;
            }
            std::vector<uint32> expected;
            for (uint32 index = 0; index < count; ++index)
                if (!std::isnan(records[index].Depth))
                    expected.push_back(index);
            std::sort(expected.begin(), expected.end(), [&records](uint32 a, uint32 b) { return DrawsBefore(records, a, b); });
            uint32 comparisons = 0;
            std::vector<uint32> order = DrawOrderOf(records, comparisons);
            EXPECT_EQ(order.size(), records.size());
            std::erase_if(order, [&records](uint32 index) { return std::isnan(records[index].Depth); });
            EXPECT_EQ(order, expected);
            if (depths == Depths::AllDiffer)
                EXPECT_EQ(comparisons, 0u);
        }
}

// A renderer left at its defaults, and an emitter with none, sort every particle by its own depth.
TEST(ParticleCompatibility, TheDefaultDrawOrderIsViewDepth)
{
    EXPECT_EQ(Components::ParticleRenderer{}.DrawOrder, Components::ParticleDrawOrder::ViewDepth);
}

// Particles face the camera's position by default: a particle close to a wide-angle camera then
// covers the part of the view it fills instead of the width a camera-plane quad spreads over, which
// drew about 1.7 times the fragments with the camera inside a smoke column.
TEST(ParticleCompatibility, TheDefaultBillboardFacesTheCameraPosition)
{
    EXPECT_EQ(Components::ParticleRenderer{}.Billboard, Components::ParticleBillboard::FaceCameraPosition);
}

// The seed smoke emits 80 a second and gives each particle up to 6.25 s: 500 alive at the peak, the
// Amount the inspector asks for.
TEST(ParticleCompatibility, TheContinuousPeakIsTheHighestRateTimesTheLongestLifetime)
{
    using namespace Particles;
    auto document = MakeDefaultStack();
    document.Lifetime = 2.0f;
    auto rate = MakeProcessorInstance(ParticleEmitRateProcessor());
    rate.Params<ParticleEmitRateParameters>().Rate = ParticleValue(40.0f, 80.0f);
    uint32 id = 0;
    std::string error;
    for (auto& phase : document.Phases)
        for (auto& processor : phase.Processors)
            processor.Enabled = processor.Descriptor != &ParticleEmitRateProcessor();
    ASSERT_TRUE(AddProcessor(document, document.EntryPhase, rate, id, error)) << error;
    EXPECT_FLOAT_EQ(ContinuousEmissionPeak(document), 160.0f) << "80 a second for the stack's 2 s";

    auto lifetime = MakeProcessorInstance(ParticlePropertyProcessor());
    lifetime.Stage = ParticleStage::Birth;
    auto& property = lifetime.Params<ParticlePropertyParameters>();
    property.Target = ParticleAttribute::Lifetime;
    property.Operation = ParticleOperation::Set;
    property.Value[0] = ParticleValue(3.75f, 6.25f);
    ASSERT_TRUE(AddProcessor(document, document.EntryPhase, lifetime, id, error)) << error;
    EXPECT_FLOAT_EQ(ContinuousEmissionPeak(document), 500.0f) << "80 a second for up to 6.25 s";
}
