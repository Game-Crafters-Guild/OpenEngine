// A model dropped into a scene still draws its materials while the drop runs the material export:
// the spawned parts hold no material of their own, and the export binds each such part to the
// .material file it writes for the slot its submesh draws. A part that holds its own material keeps it.
// A model placed again keeps the author's edits of the .material files it extracted, and the renderer draws what
// those files hold. Models in one folder whose materials share a name each show their own material file, and models
// whose file names share a stem each show their own pictures.

#include <gtest/gtest.h>

#include "Assets/AssetCreation.h"
#include "Assets/AssetRename.h"
#include "Assets/ModelMaterialFiles.h"
#include "UndoRedo/RenameAssetCommand.h"

#include "AssetCore/Asset.h"
#include "AssetCore/AssetEvents.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Materials/MaterialFileReadQueueForTests.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/RenderServices.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "LogCapture.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Types/ByteBuffer.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include "../ScopedReadOnlyFile.h"
#include "../TestTempDir.h"
#include "ScopedNewFilesDenied.h"
#include "SharedEditorEngineTest.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

using namespace GameEngine;
using GameEngine::TestUtils::MakeUniqueTempDirectory;

namespace
{

// Two one-triangle meshes, the first drawn with material "Bark", the second with "Leaves".
constexpr const char* kTreeGltf = R"({
  "asset": {"version": "2.0"},
  "scene": 0,
  "scenes": [{"nodes": [0, 1]}],
  "nodes": [{"name": "Trunk", "mesh": 0}, {"name": "Crown", "mesh": 1}],
  "meshes": [
    {"name": "Trunk", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 0}]},
    {"name": "Crown", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 1}]}
  ],
  "materials": [{"name": "Bark"}, {"name": "Leaves"}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR"}
  ],
  "bufferViews": [
    {"buffer": 0, "byteOffset": 0, "byteLength": 36},
    {"buffer": 0, "byteOffset": 36, "byteLength": 6}
  ],
  "buffers": [{"uri": "tree.bin", "byteLength": 42}]
})";

// The byte length of the position view of kTreeGltf: accessor 0 holds three VEC3 positions of float.
constexpr std::size_t kPositionViewBytes = 36;

void WriteTree(const std::filesystem::path& folder)
{
    std::ofstream(folder / "tree.gltf", std::ios::binary) << kTreeGltf;
    const std::array<Mathematics::Vector3, 3> positions{Mathematics::Vector3(0.0f, 0.0f, 0.0f),
                                                        Mathematics::Vector3(1.0f, 0.0f, 0.0f),
                                                        Mathematics::Vector3(0.0f, 1.0f, 0.0f)};
    static_assert(sizeof(positions) == kPositionViewBytes);
    const std::array<std::uint16_t, 3> indices{0, 1, 2};
    std::ofstream buffer(folder / "tree.bin", std::ios::binary);
    buffer.write(reinterpret_cast<const char*>(positions.data()), sizeof(positions));
    buffer.write(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
}

ECS::EntityHandle SpawnPart(ECS::World& world, const GUID& model, uint32 submesh, const GUID& ownMaterial)
{
    Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(model);
    renderer.meshId = submesh;
    if (!ownMaterial.IsNull())
        renderer.materialAssetGuid.Set(ownMaterial);
    return world.Create<Components::MeshRenderer>(renderer).GetHandle();
}

GUID MaterialOf(ECS::World& world, ECS::EntityHandle part)
{
    return world.GetComponent<Components::MeshRenderer>(part)->materialAssetGuid.ToGuid();
}

} // namespace

class ModelMaterialExportBindingTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }

        s_Root = MakeUniqueTempDirectory("model_material_export_binding");
        std::filesystem::create_directories(s_Root);
        AssetSourceDesc source{};
        source.Alias = "modelmaterialexport";
        source.Root = s_Root;
        // A store of its own, so the test can write a model's import setting.
        source.AuthoritativeDbFile = s_Root / "AssetDatabase.assetdb";
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        EditorTesting::UnmountAssetSource("modelmaterialexport");
        std::error_code ec;
        std::filesystem::remove_all(s_Root, ec);
    }

    static std::filesystem::path s_Root;
};

std::filesystem::path ModelMaterialExportBindingTests::s_Root;

TEST_F(ModelMaterialExportBindingTests, ADropBindsEachPartWithNoMaterialToItsSlotsFile)
{
    WriteTree(s_Root);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID tree = assets.ResolveAssetGuid(s_Root / "tree.gltf");
    ASSERT_FALSE(tree.IsNull());

    ECS::World world;
    const GUID chosen = GUID::Generate();
    const ECS::EntityHandle trunk = SpawnPart(world, tree, 0, GUID::Null());
    const ECS::EntityHandle crown = SpawnPart(world, tree, 1, GUID::Null());
    const ECS::EntityHandle painted = SpawnPart(world, tree, 1, chosen);

    Editor::ExportModelMaterials(s_Root / "tree.gltf", tree, {trunk, crown, painted}, world, assets);

    const GUID bark = assets.ResolveAssetGuid(s_Root / "Materials" / "Bark.material");
    const GUID leaves = assets.ResolveAssetGuid(s_Root / "Materials" / "Leaves.material");
    ASSERT_FALSE(bark.IsNull()) << "the export writes one file per slot";
    ASSERT_FALSE(leaves.IsNull());
    EXPECT_EQ(MaterialOf(world, trunk), bark);
    EXPECT_EQ(MaterialOf(world, crown), leaves);
    EXPECT_EQ(MaterialOf(world, painted), chosen) << "a part's own material is not replaced";

    // A second drop of the same model takes the export's session cache and binds the same way.
    const ECS::EntityHandle secondTrunk = SpawnPart(world, tree, 0, GUID::Null());
    Editor::ExportModelMaterials(s_Root / "tree.gltf", tree, {secondTrunk}, world, assets);
    EXPECT_EQ(MaterialOf(world, secondTrunk), bark);
}

// A slot that the model's slot table assigns keeps its parts following the assigned material: the drop
// binds only the parts of the other slots to their exported files.
TEST_F(ModelMaterialExportBindingTests, ADropLeavesThePartsOfAnAssignedSlotFollowingTheModel)
{
    const std::filesystem::path folder = s_Root / "assigned";
    std::filesystem::create_directories(folder);
    WriteTree(folder);
    std::ofstream(folder / "Stone.material", std::ios::binary)
        << R"({"lightingModel": "StandardPBR", "materialName": "Stone", "schemaVersion": 3,)"
        << R"( "surfaceShader": "Surfaces/standard_pbr.glsl"})";
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID tree = assets.ResolveAssetGuid(folder / "tree.gltf");
    const GUID stone = assets.ResolveAssetGuid(folder / "Stone.material");
    ASSERT_FALSE(tree.IsNull());
    ASSERT_FALSE(stone.IsNull());
    ASSERT_TRUE(assets.GetRegistry().SetMetaValue(folder / "tree.gltf", kModelMaterialSlotsMetaKey,
                                                  "[(\"Bark\", 0, [guid=\"" + stone.ToString() + "\"])]"));

    ECS::World world;
    const ECS::EntityHandle trunk = SpawnPart(world, tree, 0, GUID::Null());
    const ECS::EntityHandle crown = SpawnPart(world, tree, 1, GUID::Null());
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {trunk, crown}, world, assets);

    EXPECT_TRUE(MaterialOf(world, trunk).IsNull()) << "the Bark part follows its slot's assigned material";
    EXPECT_EQ(MaterialOf(world, crown), assets.ResolveAssetGuid(folder / "Materials" / "Leaves.material"));
}

namespace
{

// Each file under `folder` with the time of its last write, by path.
std::vector<std::pair<std::filesystem::path, std::filesystem::file_time_type>> FilesWithWriteTimes(
    const std::filesystem::path& folder)
{
    std::vector<std::pair<std::filesystem::path, std::filesystem::file_time_type>> files;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(folder))
    {
        if (entry.is_regular_file())
            files.emplace_back(entry.path(), entry.last_write_time());
    }
    std::sort(files.begin(), files.end());
    return files;
}

} // namespace

// A reimport gives the model's slots their materials in another order: a part placed afterwards gets the file of its
// slot's material, not the file of the material that the slot held before.
TEST_F(ModelMaterialExportBindingTests, APartPlacedAfterAReimportThatSwapsTheMaterialsGetsItsSlotsFile)
{
    const std::filesystem::path folder = s_Root / "swapped";
    std::filesystem::create_directories(folder);
    WriteTree(folder);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const Editor::ExportedMaterialsWatch watch = Editor::WatchExportedMaterials(assets);
    const GUID tree = assets.ResolveAssetGuid(folder / "tree.gltf");
    ASSERT_FALSE(tree.IsNull());

    ECS::World world;
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {SpawnPart(world, tree, 0, GUID::Null())}, world, assets);
    const GUID bark = assets.ResolveAssetGuid(folder / "Materials" / "Bark.material");
    const GUID leaves = assets.ResolveAssetGuid(folder / "Materials" / "Leaves.material");
    ASSERT_FALSE(bark.IsNull());
    ASSERT_FALSE(leaves.IsNull());

    std::string swapped = kTreeGltf;
    const std::string_view order = R"("materials": [{"name": "Bark"}, {"name": "Leaves"}])";
    const size_t at = swapped.find(order);
    ASSERT_NE(at, std::string::npos);
    swapped.replace(at, order.size(), R"("materials": [{"name": "Leaves"}, {"name": "Bark"}])");
    std::ofstream(folder / "tree.gltf", std::ios::binary) << swapped;
    ASSERT_EQ(assets.ReloadAssetNow(tree), ReloadOutcome::Reloaded);
    // ReloadAssetNow publishes no event: this is the event of a reload after the file changed.
    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetReloaded(tree, AssetType::Model, folder / "tree.gltf"));

    const ECS::EntityHandle trunk = SpawnPart(world, tree, 0, GUID::Null());
    const ECS::EntityHandle crown = SpawnPart(world, tree, 1, GUID::Null());
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {trunk, crown}, world, assets);
    EXPECT_EQ(MaterialOf(world, trunk), leaves) << "the trunk draws slot 0, whose material is now Leaves";
    EXPECT_EQ(MaterialOf(world, crown), bark);
}

// A model leaves memory, its file changes and it loads fresh, which raises no AssetReloaded: a part placed afterwards gets
// its slot's file.
TEST_F(ModelMaterialExportBindingTests, APartPlacedAfterTheModelLeftMemoryAndChangedGetsItsSlotsFile)
{
    const std::filesystem::path folder = s_Root / "unloaded";
    std::filesystem::create_directories(folder);
    WriteTree(folder);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const Editor::ExportedMaterialsWatch watch = Editor::WatchExportedMaterials(assets);
    const GUID tree = assets.ResolveAssetGuid(folder / "tree.gltf");
    ASSERT_FALSE(tree.IsNull());

    ECS::World world;
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {SpawnPart(world, tree, 0, GUID::Null())}, world, assets);
    const GUID bark = assets.ResolveAssetGuid(folder / "Materials" / "Bark.material");
    const GUID leaves = assets.ResolveAssetGuid(folder / "Materials" / "Leaves.material");
    ASSERT_FALSE(bark.IsNull());
    ASSERT_FALSE(leaves.IsNull());

    std::string swapped = kTreeGltf;
    const std::string_view order = R"("materials": [{"name": "Bark"}, {"name": "Leaves"}])";
    const size_t at = swapped.find(order);
    ASSERT_NE(at, std::string::npos);
    swapped.replace(at, order.size(), R"("materials": [{"name": "Leaves"}, {"name": "Bark"}])");
    std::ofstream(folder / "tree.gltf", std::ios::binary) << swapped;
    ASSERT_EQ(assets.ReloadAssetNow(tree), ReloadOutcome::Reloaded);
    // Stands for the event of the model leaving memory before its file changed: the order does not count.
    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetUnloaded(tree, AssetType::Model, folder / "tree.gltf"));

    const ECS::EntityHandle trunk = SpawnPart(world, tree, 0, GUID::Null());
    const ECS::EntityHandle crown = SpawnPart(world, tree, 1, GUID::Null());
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {trunk, crown}, world, assets);
    EXPECT_EQ(MaterialOf(world, trunk), leaves) << "the trunk draws slot 0, whose material is now Leaves";
    EXPECT_EQ(MaterialOf(world, crown), bark);
}

// A material file that the model made is deleted: a placement of the model again makes the file again.
TEST_F(ModelMaterialExportBindingTests, AModelPlacedAgainMakesItsDeletedFileAgain)
{
    const std::filesystem::path folder = s_Root / "deleted";
    std::filesystem::create_directories(folder);
    WriteTree(folder);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const Editor::ExportedMaterialsWatch watch = Editor::WatchExportedMaterials(assets);
    const GUID tree = assets.ResolveAssetGuid(folder / "tree.gltf");
    ASSERT_FALSE(tree.IsNull());

    ECS::World world;
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {SpawnPart(world, tree, 0, GUID::Null())}, world, assets);
    const std::filesystem::path barkPath = folder / "Materials" / "Bark.material";
    const GUID bark = assets.ResolveAssetGuid(barkPath);
    ASSERT_FALSE(bark.IsNull());
    ASSERT_TRUE(std::filesystem::remove(barkPath));
    // The event that the file watcher raises for the deleted file.
    assets.GetEventDispatcher().DispatchEvent(
        AssetEvent(AssetEventType::AssetDestroyed, bark, AssetType::Material, barkPath));

    const ECS::EntityHandle trunk = SpawnPart(world, tree, 0, GUID::Null());
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {trunk}, world, assets);
    EXPECT_TRUE(std::filesystem::exists(barkPath)) << "the placement makes the deleted file again";
    EXPECT_EQ(MaterialOf(world, trunk), assets.ResolveAssetGuid(barkPath));
}

// A placement of a model again with nothing changed makes no file and writes none of the files the model made.
TEST_F(ModelMaterialExportBindingTests, AModelPlacedAgainWithNothingChangedWritesNoFile)
{
    const std::filesystem::path folder = s_Root / "unchanged";
    std::filesystem::create_directories(folder);
    WriteTree(folder);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const Editor::ExportedMaterialsWatch watch = Editor::WatchExportedMaterials(assets);
    const GUID tree = assets.ResolveAssetGuid(folder / "tree.gltf");
    ASSERT_FALSE(tree.IsNull());

    ECS::World world;
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {SpawnPart(world, tree, 0, GUID::Null())}, world, assets);
    const auto before = FilesWithWriteTimes(folder);

    const ECS::EntityHandle trunk = SpawnPart(world, tree, 0, GUID::Null());
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {trunk}, world, assets);
    EXPECT_EQ(FilesWithWriteTimes(folder), before);
    EXPECT_EQ(MaterialOf(world, trunk), assets.ResolveAssetGuid(folder / "Materials" / "Bark.material"));
}

namespace
{

// One triangle drawn with the material "Bark", whose base color is the embedded image 0 ("DUMMY!" as a PNG).
constexpr const char* kBarkGltf = R"({
  "asset": {"version": "2.0"},
  "scene": 0,
  "scenes": [{"nodes": [0]}],
  "nodes": [{"name": "Trunk", "mesh": 0}],
  "meshes": [{"name": "Trunk", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 0}]}],
  "materials": [{"name": "Bark", "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}}}],
  "textures": [{"source": 0}],
  "images": [{"uri": "data:image/png;base64,RFVNTVkh"}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR"}
  ],
  "bufferViews": [
    {"buffer": 0, "byteOffset": 0, "byteLength": 36},
    {"buffer": 0, "byteOffset": 36, "byteLength": 6}
  ],
  "buffers": [{"byteLength": 42,
               "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIA"}]
})";

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void WriteText(const std::filesystem::path& path, std::string_view text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

// The material "Bark" as its author edited it: a Mask material with roughness 0.25 and the given textures.
std::string EditedBark(std::string_view textures)
{
    return std::string(R"({"schemaVersion": 3, "materialName": "Bark", "lightingModel": "StandardPBR", )"
                       R"("alphaMode": "Mask", "properties": {"roughness": 0.25}, "textures": )") +
           std::string(textures) + "}\n";
}

MaterialDocument LoadMaterial(const std::filesystem::path& path)
{
    const std::string text = ReadText(path);
    MaterialAsset material(GUID::Null(), path);
    EXPECT_TRUE(material.LoadFromData(std::span(reinterpret_cast<const uint8*>(text.data()), text.size()))) << text;
    return material.GetDocument();
}

float Roughness(const MaterialDocument& material)
{
    const auto found = material.properties.find("roughness");
    const float* value = found == material.properties.end() ? nullptr : std::get_if<float>(&found->second);
    return value ? *value : -1.0f;
}

std::string TextureOf(const MaterialDocument& material, const std::string& slot)
{
    const auto found = material.textures.find(slot);
    return found == material.textures.end() ? std::string("<no texture in '" + slot + "'>") : found->second;
}

bool AnyLineNames(const std::vector<Logger::LogMessage>& lines, std::string_view first, std::string_view second)
{
    for (const Logger::LogMessage& line : lines)
        if (line.Message.find(first) != std::string::npos && line.Message.find(second) != std::string::npos)
            return true;
    return false;
}

// The folder of the running test: its own model id, so the session cache of the export does not skip the work.
std::filesystem::path TestFolder(const std::filesystem::path& root)
{
    return root / ::testing::UnitTest::GetInstance()->current_test_info()->name();
}

// Writes a texture file and returns its registered id.
std::string Texture(const std::filesystem::path& path)
{
    WriteText(path, "DUMMY!");
    const GUID guid = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(path);
    EXPECT_FALSE(guid.IsNull()) << PathToUtf8(path) << " does not register";
    return guid.ToString();
}

// Places the model of `gltf`, written to `folder`, as a drop does.
void PlaceModel(const std::filesystem::path& folder, const char* gltf, const std::string& fileName)
{
    WriteText(folder / fileName, gltf);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID model = assets.ResolveAssetGuid(folder / fileName);
    ASSERT_FALSE(model.IsNull());
    ECS::World world;
    Editor::ExportModelMaterials(folder / fileName, model, {}, world, assets);
}

} // namespace

// A model placed again keeps the author's values, render state and textures in the .material file it extracted
// before, and only the embedded reference changes to the extracted file.
TEST_F(ModelMaterialExportBindingTests, APlacedModelKeepsTheAuthorsEditsOfItsMaterialAndResolvesItsTexture)
{
    const std::filesystem::path folder = TestFolder(s_Root);
    const std::string painted = Texture(folder / "textures" / "PaintedBark.png");
    const std::string added = Texture(folder / "textures" / "Moss.png");
    const std::filesystem::path bark = folder / "Materials" / "Bark.material";
    WriteText(bark, EditedBark(R"({"albedoMap": ")" + painted + R"(", "normalMap": "__embedded:0", "detailMap": ")" +
                               added + R"("})"));

    PlaceModel(folder, kBarkGltf, "bark.gltf");

    const MaterialDocument material = LoadMaterial(bark);
    EXPECT_FLOAT_EQ(Roughness(material), 0.25f) << "the author's value was replaced by the model's";
    EXPECT_EQ(material.alphaMode, MaterialAlphaMode::Mask);
    EXPECT_EQ(TextureOf(material, "albedoMap"), painted) << "the author's texture was replaced by the model's";
    EXPECT_EQ(TextureOf(material, "detailMap"), added) << "the texture the author added was removed";
    const GUID extracted =
        EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(folder / "textures" / "bark_tex0.png");
    ASSERT_FALSE(extracted.IsNull()) << "the model's image was not extracted";
    EXPECT_EQ(TextureOf(material, "normalMap"), extracted.ToString());
}

// A reference that no extracted texture resolves stays and is named; the file is not written.
TEST_F(ModelMaterialExportBindingTests, APlacementWritesNothingAndNamesTheReferenceThatStays)
{
    const std::filesystem::path folder = TestFolder(s_Root);
    const std::string painted = Texture(folder / "textures" / "PaintedBark.png");
    const std::filesystem::path bark = folder / "Materials" / "Bark.material";
    const std::string authored = EditedBark(R"({"albedoMap": ")" + painted + R"(", "normalMap": "__embedded:5"})");
    WriteText(bark, authored);

    std::vector<Logger::LogMessage> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        PlaceModel(folder, kBarkGltf, "bark.gltf");
    }

    EXPECT_EQ(ReadText(bark), authored) << "the placement wrote the file";
    EXPECT_TRUE(AnyLineNames(warnings, "__embedded:5", "Bark.material")) << "no line names the reference that stays";
}

// A file that does not load as a material keeps its bytes, and the log names it.
TEST_F(ModelMaterialExportBindingTests, AMaterialFileThatDoesNotLoadIsLeftAsItIs)
{
    const std::filesystem::path folder = TestFolder(s_Root);
    const std::filesystem::path bark = folder / "Materials" / "Bark.material";
    const std::string broken = R"({"materialName": "Bark", "textures": {"albedoMap": "__embedded:0"})";
    WriteText(bark, broken);

    std::vector<Logger::LogMessage> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        PlaceModel(folder, kBarkGltf, "bark.gltf");
    }

    EXPECT_EQ(ReadText(bark), broken) << "the placement wrote over a file that does not load";
    EXPECT_TRUE(AnyLineNames(warnings, "Bark.material", "does not load")) << "no line names the file";
}

// A material file that the queue cannot read (its job system stopped first) keeps its bytes, and the log names it.
TEST_F(ModelMaterialExportBindingTests, AMaterialFileThatCannotBeReadIsLeftAsItIs)
{
    const std::filesystem::path folder = TestFolder(s_Root);
    const std::filesystem::path bark = folder / "Materials" / "Bark.material";
    const std::string authored = EditedBark(R"({"albedoMap": "__embedded:0"})");
    WriteText(bark, authored);
    ::JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue reads(pool);
    pool.Shutdown();

    std::vector<Logger::LogMessage> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Editor::MaterialRows::SetFileReadQueueForTests(&reads);
        PlaceModel(folder, kBarkGltf, "bark.gltf");
        Editor::MaterialRows::SetFileReadQueueForTests(std::nullopt);
    }

    EXPECT_EQ(ReadText(bark), authored) << "the placement wrote over a file that it could not read";
    EXPECT_TRUE(AnyLineNames(warnings, "Bark.material", "cannot read")) << "no line names the file";
}

// A .material file in MaterialX form is never written as JSON: it keeps its bytes, and the log says why its embedded
// reference stays.
TEST_F(ModelMaterialExportBindingTests, AMaterialXFileKeepsItsEmbeddedReference)
{
    const std::filesystem::path folder = TestFolder(s_Root);
    const std::filesystem::path bark = folder / "Materials" / "Bark.material";
    const std::string materialX = R"(<?xml version="1.0"?>
<!-- base color from __embedded:0 -->
<materialx version="1.39">
  <open_pbr_surface name="Bark" type="surfaceshader">
    <input name="base_color" type="color3" value="0.4, 0.3, 0.2"/>
  </open_pbr_surface>
</materialx>
)";
    WriteText(bark, materialX);

    std::vector<Logger::LogMessage> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        PlaceModel(folder, kBarkGltf, "bark.gltf");
    }

    EXPECT_EQ(ReadText(bark), materialX) << "the placement wrote over a MaterialX file";
    EXPECT_TRUE(AnyLineNames(warnings, "Bark.material", "is not a JSON material file")) << "no line names the file";
}

// The model's material slots exported before, with the renderer on a device with no window.
class ModelMaterialExportRenderTests : public ModelMaterialExportBindingTests
{
  protected:
    void SetUp() override
    {
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_EQ(EngineCore::GetInstance().GetRenderServices(), nullptr);
        ASSERT_TRUE(m_RenderServices.Initialize(device));
        ASSERT_TRUE(EngineCore::GetInstance().EnableRenderingLoop(&m_RenderServices));
        m_LoopEnabled = true;
    }

    void TearDown() override
    {
        if (m_LoopEnabled)
            EngineCore::GetInstance().DisableRenderingLoop();
        if (m_RenderServices.GetDevice())
            m_RenderServices.Shutdown();
    }

    Engine::Renderer::RenderServices m_RenderServices;
    bool m_LoopEnabled = false;
};

// At the first placement in a session, the renderer draws what the author's file holds, not the model's material.
TEST_F(ModelMaterialExportRenderTests, AFirstPlacementShowsTheAuthorsFile)
{
    const std::filesystem::path folder = TestFolder(s_Root);
    std::filesystem::create_directories(folder);
    WriteTree(folder);
    const std::filesystem::path bark = folder / "Materials" / "Bark.material";
    WriteText(bark, EditedBark("{}"));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID tree = assets.ResolveAssetGuid(folder / "tree.gltf");
    ASSERT_FALSE(tree.IsNull());

    ECS::World world;
    Editor::ExportModelMaterials(folder / "tree.gltf", tree, {}, world, assets);

    const GUID barkGuid = assets.ResolveAssetGuid(bark);
    ASSERT_FALSE(barkGuid.IsNull());
    const Engine::Renderer::Material* shown = m_RenderServices.Materials().Registry().Find(barkGuid);
    ASSERT_NE(shown, nullptr) << "the export registered no material for the file";
    EXPECT_EQ(shown->GetAlphaMode(), MaterialAlphaMode::Mask) << "the renderer shows the model's material";
}

// The renderer gets the textures that the author's file names by their path only. A path without a file gives one line.
TEST_F(ModelMaterialExportRenderTests, AFirstPlacementFindsTheTexturesThatTheAuthorsFileNamesByPath)
{
    const std::filesystem::path folder = TestFolder(s_Root);
    std::filesystem::create_directories(folder);
    WriteTree(folder);
    WriteText(folder / "bark.png", "DUMMY!");
    const std::string inFolder = R"({"path": ")" + PathToUtf8(folder.filename());
    WriteText(folder / "Materials" / "Bark.material",
              EditedBark(R"({"albedoMap": )" + inFolder + R"(/bark.png"}, "normalMap": )" + inFolder +
                         R"(/lost.png"}})"));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID tree = assets.ResolveAssetGuid(folder / "tree.gltf");
    ASSERT_FALSE(tree.IsNull());

    ECS::World world;
    std::vector<Logger::LogMessage> warnings;
    {
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Editor::ExportModelMaterials(folder / "tree.gltf", tree, {}, world, assets);
        Logger::Log::Flush();
    }
    EXPECT_TRUE(AnyLineNames(warnings, "no texture is at", "lost.png")) << "the capture is not live";
    EXPECT_FALSE(AnyLineNames(warnings, "no texture is at", "bark.png")) << "the placement did not find the texture";
}

namespace
{

// A model with one triangle part for each material of `namesJson`, each name as the text of a JSON string, all of the
// given roughness. An empty name gives a material with no name.
std::string ModelGltf(std::span<const std::string_view> namesJson, float roughness)
{
    std::string meshes;
    std::string materials;
    for (size_t index = 0; index < namesJson.size(); ++index)
    {
        const std::string separator = index == 0 ? "" : ", ";
        meshes += separator + R"({"primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": )" +
                  std::to_string(index) + "}]}";
        materials += separator + R"({"name": ")" + std::string(namesJson[index]) +
                     R"(", "pbrMetallicRoughness": {"roughnessFactor": )" + std::to_string(roughness) + "}}";
    }
    std::string nodes;
    std::string meshNodes;
    for (size_t index = 0; index < namesJson.size(); ++index)
    {
        nodes += (index == 0 ? "" : ", ") + std::to_string(index);
        meshNodes += std::string(index == 0 ? "" : ", ") + R"({"mesh": )" + std::to_string(index) + "}";
    }
    return R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [)" + nodes + R"(]}],
  "nodes": [)" + meshNodes + R"(],
  "meshes": [)" + meshes + R"(],
  "materials": [)" + materials + R"(],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR"}
  ],
  "bufferViews": [
    {"buffer": 0, "byteOffset": 0, "byteLength": 36},
    {"buffer": 0, "byteOffset": 36, "byteLength": 6}
  ],
  "buffers": [{"byteLength": 42,
               "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIA"}]
})";
}

// A model with one triangle drawn with one material, whose name is `nameJson` as the text of a JSON string.
std::string OneMaterialGltf(std::string_view nameJson, float roughness)
{
    const std::array<std::string_view, 1> names{nameJson};
    return ModelGltf(names, roughness);
}

// The .material files of a folder.
int MaterialFileCount(const std::filesystem::path& folder)
{
    int count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec))
        count += LowerCaseExtension(entry.path()) == ".material" ? 1 : 0;
    return count;
}

} // namespace

// Models in one folder whose materials share a name, in a project mounted as the Editor mounts it (each asset gets the
// id of its path at each mount): the project's asset database records which model made each material file, and
// SaveAndMountAgain keeps its redirects. The project starts in its first session, without a derived cache: in a later
// session the record of a deleted file goes with it.
class ModelMaterialFileNameTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Dir = MakeUniqueTempDirectory("model_material_file_name");
        std::filesystem::create_directories(m_Dir);
        m_Pool = std::make_unique<::JobSystem::WorkStealingThreadPool>(2);
        m_Reads = std::make_unique<FileSystem::FileReadQueue>(*m_Pool);
        Mount();
    }

    void TearDown() override
    {
        m_Assets.reset();
        m_Reads.reset();
        m_Pool.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Dir, ec);
    }

    void Mount()
    {
        m_Assets = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Assets->Initialize(m_Reads.get()));
        AssetSourceDesc source{};
        source.Alias = "project";
        source.Root = m_Dir;
        source.DerivedIdentity = true;
        source.AuthoritativeDbFile = m_Dir / "AssetDatabase.assetdb";
        ASSERT_TRUE(m_Assets->RegisterSource(source));
        m_MadeFileRecords = Editor::KeepRecordsOfMadeFiles(*m_Assets);
    }

    // Saves the project's asset database and mounts the folder in a new manager, as a clone of the project opens it.
    void SaveAndMountAgain()
    {
        ASSERT_TRUE(m_Assets->GetRegistry().SaveToFile(m_Dir / "AssetDatabase.assetdb"));
        m_Assets.reset();
        Mount();
    }

    GUID Resolve(const std::filesystem::path& path) { return m_Assets->ResolveAssetGuid(path); }

    // The value of the key `key` that the project records on the file `path`, or nothing.
    std::optional<std::string> Meta(const std::filesystem::path& path, const char* key)
    {
        std::string value;
        if (!m_Assets->GetRegistry().TryGetMetaValue(path, key, value))
            return std::nullopt;
        return value;
    }

    // The model that the project records made the material file `path`, or a null id.
    GUID Maker(const std::filesystem::path& path)
    {
        const std::optional<std::string> value = Meta(path, Editor::kModelMaterialMakerMetaKey);
        return value ? GUID(String(value->c_str())) : GUID::Null();
    }

    // The model that the project records made the picture file `path`, or a null id.
    GUID PictureMaker(const std::filesystem::path& path)
    {
        const std::optional<std::string> value = Meta(path, Editor::kModelPictureMakerMetaKey);
        return value ? GUID(String(value->c_str())) : GUID::Null();
    }

    // The path of the material file that the model `model` at `modelFile` uses for its material slot `index`, whose
    // material the model names `name`, as the inspector and the export find it. The file need not exist.
    std::filesystem::path PathShownFor(const std::filesystem::path& modelFile, const GUID& model, uint32_t index,
                                       const std::string& name)
    {
        ImportedMaterialData material{};
        material.Name = name.c_str();
        return Editor::ModelMaterialFilePath(modelFile, model, index, material, *m_Assets);
    }

    // The id of the file of PathShownFor.
    GUID FileShownFor(const std::filesystem::path& modelFile, const GUID& model, uint32_t index,
                      const std::string& name)
    {
        return Resolve(PathShownFor(modelFile, model, index, name));
    }

    // Places the model `fileName` with one part that holds no material, and returns the material the part is bound to.
    // Keep the result in a variable before an assertion looks up a file that the placement writes: the order of the two
    // values of an assertion is open.
    GUID Place(const std::filesystem::path& folder, const std::string& gltf, const std::string& fileName)
    {
        WriteText(folder / fileName, gltf);
        const GUID model = Resolve(folder / fileName);
        EXPECT_FALSE(model.IsNull()) << fileName << " does not register";
        ECS::World world;
        const ECS::EntityHandle part = SpawnPart(world, model, 0, GUID::Null());
        Editor::ExportModelMaterials(folder / fileName, model, {part}, world, *m_Assets);
        return MaterialOf(world, part);
    }

    // Places "chair.gltf" (roughness 0.25) and "table.gltf" (roughness 0.75), whose materials are both "Wood", in the
    // given order; each part shows its own model's material.
    void PlaceBothInOrder(const std::filesystem::path& folder, bool chairFirst)
    {
        const std::string chair = OneMaterialGltf("Wood", 0.25f);
        const std::string table = OneMaterialGltf("Wood", 0.75f);
        const char* firstName = chairFirst ? "chair.gltf" : "table.gltf";
        const char* secondName = chairFirst ? "table.gltf" : "chair.gltf";
        const float firstRoughness = chairFirst ? 0.25f : 0.75f;
        const float secondRoughness = chairFirst ? 0.75f : 0.25f;
        const std::filesystem::path plain = folder / "Materials" / "Wood.material";
        const std::filesystem::path longer = folder / "Materials" / (std::string("Wood (") + secondName + ").material");

        const GUID first = Place(folder, chairFirst ? chair : table, firstName);
        ASSERT_EQ(Maker(plain), Resolve(folder / firstName)) << "the project records no maker of the material file";
        std::vector<Logger::LogMessage> lines;
        GUID second;
        {
            const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
            second = Place(folder, chairFirst ? table : chair, secondName);
        }

        EXPECT_EQ(first, Resolve(plain));
        ASSERT_TRUE(std::filesystem::exists(longer)) << "the second model got no material file of its own";
        EXPECT_EQ(second, Resolve(longer)) << "the second model shows the first model's material";
        EXPECT_EQ(Maker(longer), Resolve(folder / secondName));
        EXPECT_FLOAT_EQ(Roughness(LoadMaterial(plain)), firstRoughness);
        EXPECT_FLOAT_EQ(Roughness(LoadMaterial(longer)), secondRoughness);
        EXPECT_TRUE(AnyLineNames(lines, PathToUtf8(longer.filename()), firstName))
            << "no line says which file was made for the second model and why";
    }

    std::filesystem::path m_Dir;
    std::unique_ptr<::JobSystem::WorkStealingThreadPool> m_Pool;
    std::unique_ptr<FileSystem::FileReadQueue> m_Reads;
    std::unique_ptr<AssetManager> m_Assets;
    // The records of made files follow a rename, as the Editor subscribes them.
    EventSubscription m_MadeFileRecords;
};

// Two models whose materials are both "Wood" each show their own material, in either order of placement.
TEST_F(ModelMaterialFileNameTests, TwoModelsWithAMaterialOfOneNameEachShowTheirOwn)
{
    {
        SCOPED_TRACE("chair first");
        PlaceBothInOrder(m_Dir / "chair_first", true);
    }
    {
        SCOPED_TRACE("table first");
        PlaceBothInOrder(m_Dir / "table_first", false);
    }
}

// Material names that differ only in letter case name one file: the second model gets a file of its own.
TEST_F(ModelMaterialFileNameTests, MaterialNamesThatDifferInLetterCaseAreOneName)
{
    const std::filesystem::path folder = m_Dir / "case";
    const GUID chair = Place(folder, OneMaterialGltf("wood", 0.25f), "chair.gltf");
    const GUID table = Place(folder, OneMaterialGltf("Wood", 0.75f), "table.gltf");

    const std::filesystem::path longer = folder / "Materials" / "Wood (table.gltf).material";
    ASSERT_TRUE(std::filesystem::exists(longer)) << "the second model got no material file of its own";
    EXPECT_EQ(table, Resolve(longer));
    EXPECT_EQ(chair, Resolve(folder / "Materials" / "wood.material"));
    EXPECT_FLOAT_EQ(Roughness(LoadMaterial(folder / "Materials" / "wood.material")), 0.25f);
    EXPECT_EQ(MaterialFileCount(folder / "Materials"), 2);
}

// A model placed in a later session uses the file that the project records it made, with the same id and bytes.
TEST_F(ModelMaterialFileNameTests, AModelPlacedAgainUsesTheFileItMade)
{
    const std::filesystem::path folder = m_Dir / "again";
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    const std::string authored = R"({"schemaVersion": 3, "materialName": "Wood", "properties": {"roughness": 0.5}})";
    WriteText(wood, authored);
    WriteText(folder / "chair.gltf", OneMaterialGltf("Wood", 0.25f));
    ASSERT_TRUE(m_Assets->GetRegistry().SetMetaValue(wood, Editor::kModelMaterialNameMetaKey, "Wood"));
    ASSERT_TRUE(m_Assets->GetRegistry().SetMetaValue(wood, Editor::kModelMaterialMakerMetaKey,
                                                     Resolve(folder / "chair.gltf").ToString().c_str()));

    const GUID again = Place(folder, OneMaterialGltf("Wood", 0.25f), "chair.gltf");
    EXPECT_EQ(again, Resolve(wood));
    EXPECT_EQ(ReadText(wood), authored);
    EXPECT_EQ(MaterialFileCount(folder / "Materials"), 1);
}

// In a clone of the project, with an empty cache, a model placed first does not take the file that another model
// made: the chair keeps the file it made, with the author's edit.
TEST_F(ModelMaterialFileNameTests, AModelPlacedFirstInACloneLeavesTheFileAnotherModelMade)
{
    const std::filesystem::path folder = m_Dir / "clone";
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    const std::string authored = R"({"schemaVersion": 3, "materialName": "Wood", "properties": {"roughness": 0.5}})";
    const std::string chairGltf = OneMaterialGltf("Wood", 0.25f);
    Place(folder, chairGltf, "chair.gltf");
    WriteText(wood, authored);
    SaveAndMountAgain();

    const GUID table = Place(folder, OneMaterialGltf("Wood", 0.75f), "table.gltf");
    const GUID chair = Place(folder, chairGltf, "chair.gltf");

    EXPECT_EQ(table, Resolve(folder / "Materials" / "Wood (table.gltf).material"))
        << "the table took the file that the chair made";
    EXPECT_EQ(chair, Resolve(wood));
    // The chair's placement above can bind from the export's session cache; the lookup itself is checked here.
    EXPECT_EQ(FileShownFor(folder / "chair.gltf", Resolve(folder / "chair.gltf"), 0, "Wood"), Resolve(wood));
    EXPECT_EQ(ReadText(wood), authored);
    EXPECT_EQ(MaterialFileCount(folder / "Materials"), 2);
}

// A model renamed, then moved to another folder, keeps the file it made: no further file is made for it.
TEST_F(ModelMaterialFileNameTests, ARenamedOrMovedModelKeepsTheFileItMade)
{
    const std::filesystem::path folder = m_Dir / "rename";
    Place(folder, OneMaterialGltf("Wood", 0.75f), "table.gltf");
    const std::filesystem::path own = folder / "Materials" / "Wood (chair.gltf).material";
    const GUID placed = Place(folder, OneMaterialGltf("Wood", 0.25f), "chair.gltf"); // makes the file that `own` names
    ASSERT_EQ(placed, Resolve(own));
    const GUID chair = Resolve(folder / "chair.gltf");
    SaveAndMountAgain();
    AssetRegistry& registry = m_Assets->GetRegistry();

    const std::filesystem::path renamed = folder / "armchair.gltf";
    std::filesystem::rename(folder / "chair.gltf", renamed);
    ASSERT_TRUE(registry.TryRenameAssetPath(folder / "chair.gltf", renamed));
    const GUID shownWhenRenamed = FileShownFor(renamed, chair, 0, "Wood");
    EXPECT_EQ(shownWhenRenamed, Resolve(own)) << "the renamed model lost its file";

    const std::filesystem::path moved = m_Dir / "moved" / "armchair.gltf";
    std::filesystem::create_directories(moved.parent_path());
    std::filesystem::rename(renamed, moved);
    ASSERT_TRUE(registry.TryRenameAssetPath(renamed, moved));
    const GUID shownWhenMoved = FileShownFor(moved, chair, 0, "Wood");
    EXPECT_EQ(shownWhenMoved, Resolve(own)) << "the moved model lost its file";
}

// A model renamed in one session, then moved to another folder in the next, is placed again in each later session: it
// uses the file it made, with the author's edit. Each mount gives the model the id of its new path; the redirect of
// each rename leads the recorded id to it.
TEST_F(ModelMaterialFileNameTests, ARenamedOrMovedModelKeepsTheFileItMadeInALaterSession)
{
    const std::filesystem::path folder = m_Dir / "later";
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    const std::string authored = R"({"schemaVersion": 3, "materialName": "Wood", "properties": {"roughness": 0.5}})";
    const std::string chairGltf = OneMaterialGltf("Wood", 0.25f);
    Place(folder, chairGltf, "chair.gltf");
    const GUID chair = Resolve(folder / "chair.gltf");
    WriteText(wood, authored);

    const std::filesystem::path renamed = folder / "armchair.gltf";
    std::filesystem::rename(folder / "chair.gltf", renamed);
    ASSERT_TRUE(m_Assets->GetRegistry().TryRenameAssetPath(folder / "chair.gltf", renamed));
    SaveAndMountAgain();
    ASSERT_NE(Resolve(renamed), chair) << "the mount kept the old id, so this test proves nothing";
    const GUID placedAfterRename = Place(folder, chairGltf, "armchair.gltf");
    EXPECT_EQ(placedAfterRename, Resolve(wood)) << "the renamed model lost its file";
    EXPECT_EQ(FileShownFor(renamed, Resolve(renamed), 0, "Wood"), Resolve(wood));

    const std::filesystem::path moved = m_Dir / "later_moved" / "armchair.gltf";
    std::filesystem::create_directories(moved.parent_path());
    std::filesystem::rename(renamed, moved);
    ASSERT_TRUE(m_Assets->GetRegistry().TryRenameAssetPath(renamed, moved));
    SaveAndMountAgain();
    const GUID placedAfterMove = Place(moved.parent_path(), chairGltf, "armchair.gltf");
    EXPECT_EQ(placedAfterMove, Resolve(wood)) << "the moved model lost its file";
    EXPECT_EQ(FileShownFor(moved, Resolve(moved), 0, "Wood"), Resolve(wood));

    EXPECT_EQ(ReadText(wood), authored);
    EXPECT_EQ(MaterialFileCount(folder / "Materials"), 1);
    EXPECT_FALSE(std::filesystem::exists(moved.parent_path() / "Materials")) << "the moved model got a file of its own";
}

// A file named "Materials" beside a model stops its new material file: the error names that folder and stays the
// only change, so the user knows what to make.
TEST_F(ModelMaterialFileNameTests, AFileNamedMaterialsBesideAModelIsNamedInTheError)
{
    const std::filesystem::path folder = m_Dir / "blocked";
    const std::filesystem::path blocker = folder / "Materials";
    WriteText(blocker, "not a folder");

    std::vector<Logger::LogMessage> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        Place(folder, OneMaterialGltf("Wood", 0.5f), "chair.gltf");
    }
    EXPECT_TRUE(AnyLineNames(errors, PathToUtf8(blocker), "cannot make the folder"))
        << "no error names the folder that could not be made";
    EXPECT_TRUE(AnyLineNames(errors, PathToUtf8(blocker), "rename or move it"))
        << "the error does not say what to do about the file";
    EXPECT_TRUE(std::filesystem::is_regular_file(blocker));
    EXPECT_EQ(ReadText(blocker), "not a folder");
}

// A file with no recorded maker (made by hand, or by an Editor before the record) stays in use by each model, with
// its id and bytes; a placement records no maker, and one line says how to give a model its own material.
TEST_F(ModelMaterialFileNameTests, AFileWithNoRecordedMakerStaysInUse)
{
    const std::filesystem::path folder = m_Dir / "before";
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    const std::string authored = R"({"schemaVersion": 3, "materialName": "Wood", "properties": {"roughness": 0.5}})";
    WriteText(wood, authored);
    const GUID woodGuid = Resolve(wood);
    ASSERT_TRUE(Maker(wood).IsNull());

    std::vector<Logger::LogMessage> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        EXPECT_EQ(Place(folder, OneMaterialGltf("Wood", 0.75f), "table.gltf"), woodGuid);
        EXPECT_EQ(Place(folder, OneMaterialGltf("Wood", 0.25f), "chair.gltf"), woodGuid);
    }
    EXPECT_EQ(ReadText(wood), authored);
    EXPECT_EQ(MaterialFileCount(folder / "Materials"), 1);
    EXPECT_TRUE(Maker(wood).IsNull()) << "a placement recorded a maker of a file it did not make";
    EXPECT_TRUE(AnyLineNames(lines, PathToUtf8(wood), "New Material"))
        << "no line says that the file is shared and how to give a model its own";
}

// A material name with a character that file systems refuse gives a new file a name with '_' in its place.
TEST_F(ModelMaterialFileNameTests, AMaterialNameWithAColonGivesALegalFileName)
{
    const std::filesystem::path folder = m_Dir / "colon";
    const std::filesystem::path file = folder / "Materials" / "Oak_Dark.material";
    const GUID part = Place(folder, OneMaterialGltf("Oak:Dark", 0.5f), "shelf.gltf");

    ASSERT_TRUE(std::filesystem::exists(file)) << "the new file name keeps the refused character";
    EXPECT_EQ(part, Resolve(file));
    EXPECT_EQ(FileShownFor(folder / "shelf.gltf", Resolve(folder / "shelf.gltf"), 0, "Oak:Dark"), Resolve(file));
    EXPECT_EQ(MaterialFileCount(folder / "Materials"), 1);
}

// One model with the materials "Wood" and "Wood (dark)": after the author renames both files, and moves the file of
// "Wood" to another folder, each slot keeps its own file, because the project records the slot of each file. When
// that folder is gone, the slot gets its plain file beside the model again.
TEST_F(ModelMaterialFileNameTests, WoodBesideWoodDarkKeepsItsOwnFileUnderAnyName)
{
    const std::filesystem::path folder = m_Dir / "dark";
    const std::array<std::string_view, 2> names{"Wood", "Wood (dark)"};
    Place(folder, ModelGltf(names, 0.25f), "chair.gltf");
    const GUID chair = Resolve(folder / "chair.gltf");
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    const std::filesystem::path dark = folder / "Materials" / "Wood (dark).material";
    ASSERT_TRUE(std::filesystem::exists(wood) && std::filesystem::exists(dark)) << "a slot got no file of its own";
    EXPECT_EQ(Meta(dark, Editor::kModelMaterialNameMetaKey), "Wood (dark)");

    AssetRegistry& registry = m_Assets->GetRegistry();
    const std::filesystem::path seat = m_Dir / "library" / "Chair seat.material";
    std::filesystem::create_directories(seat.parent_path());
    std::filesystem::rename(wood, seat);
    ASSERT_TRUE(registry.TryRenameAssetPath(wood, seat));
    const std::filesystem::path back = folder / "Materials" / "Chair back.material";
    std::filesystem::rename(dark, back);
    ASSERT_TRUE(registry.TryRenameAssetPath(dark, back));

    EXPECT_EQ(FileShownFor(folder / "chair.gltf", chair, 0, "Wood"), Resolve(seat))
        << "the slot \"Wood\" lost its renamed and moved file";
    EXPECT_EQ(FileShownFor(folder / "chair.gltf", chair, 1, "Wood (dark)"), Resolve(back))
        << "the slot \"Wood (dark)\" lost its renamed file";

    std::filesystem::remove_all(seat.parent_path());
    EXPECT_EQ(PathShownFor(folder / "chair.gltf", chair, 0, "Wood"), wood)
        << "the slot keeps a file whose folder is gone, so it cannot be made again";
}

// One model with the materials "Oak:Dark", "Oak_Dark" and "Oak?Dark", whose new file names are all "Oak_Dark": the
// first slot gets the plain file, and the others get the longer name and then the numbered name, with no line, since
// no other model made a file. In a later session each slot finds its own file.
TEST_F(ModelMaterialFileNameTests, SlotsOfOneModelWhoseFileNamesMeetGetNumberedFiles)
{
    const std::filesystem::path folder = m_Dir / "oak";
    const std::array<std::string_view, 3> names{"Oak:Dark", "Oak_Dark", "Oak?Dark"};
    std::vector<Logger::LogMessage> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        Place(folder, ModelGltf(names, 0.5f), "shelf.gltf");
    }
    const GUID shelf = Resolve(folder / "shelf.gltf");
    const std::filesystem::path plain = folder / "Materials" / "Oak_Dark.material";
    const std::filesystem::path longer = folder / "Materials" / "Oak_Dark (shelf.gltf).material";
    const std::filesystem::path numbered = folder / "Materials" / "Oak_Dark (shelf.gltf 2).material";
    ASSERT_TRUE(std::filesystem::exists(plain) && std::filesystem::exists(longer) && std::filesystem::exists(numbered))
        << "a slot got no file of its own";
    EXPECT_EQ(MaterialFileCount(folder / "Materials"), 3);
    EXPECT_FALSE(AnyLineNames(lines, "Each model keeps its own material", "shelf.gltf"))
        << "a line says that another model made a file";

    SaveAndMountAgain();
    EXPECT_EQ(FileShownFor(folder / "shelf.gltf", shelf, 0, "Oak:Dark"), Resolve(plain));
    EXPECT_EQ(FileShownFor(folder / "shelf.gltf", shelf, 1, "Oak_Dark"), Resolve(longer));
    EXPECT_EQ(FileShownFor(folder / "shelf.gltf", shelf, 2, "Oak?Dark"), Resolve(numbered));
}

// In the first session the record of a model's material file outlives the file: a delete keeps the record in the
// project's asset database, and the lookup by path reads it. So another model does not take the path of the deleted
// file, and the model that made it gets its own path back.
TEST_F(ModelMaterialFileNameTests, ADeletedFileOfOneModelIsNotTakenByAnother)
{
    const std::filesystem::path folder = m_Dir / "deleted";
    const GUID chairPart = Place(folder, OneMaterialGltf("Wood", 0.25f), "chair.gltf");
    const GUID chair = Resolve(folder / "chair.gltf");
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    ASSERT_EQ(chairPart, Resolve(wood));
    std::filesystem::remove(wood);
    (void)m_Assets->GetRegistry().TryUnregisterAssetByPath(wood);
    ASSERT_EQ(Maker(wood), chair) << "the delete dropped the record, so this test proves nothing";

    const GUID table = Place(folder, OneMaterialGltf("Wood", 0.75f), "table.gltf");

    const std::filesystem::path longer = folder / "Materials" / "Wood (table.gltf).material";
    EXPECT_EQ(table, Resolve(longer)) << "the table took the path of the chair's deleted file";
    EXPECT_EQ(Maker(wood), chair) << "the table's placement wrote over the record of the chair's file";
    EXPECT_FALSE(std::filesystem::exists(wood));
    EXPECT_EQ(PathShownFor(folder / "chair.gltf", chair, 0, "Wood"), wood) << "the chair lost the path of its file";
}

// Slots whose materials have no name are recorded by their index: after the author renames the model and the file of
// slot 0, each slot keeps its own file. The inspector and the export find the same file.
TEST_F(ModelMaterialFileNameTests, AnUnnamedSlotOfARenamedModelKeepsItsFile)
{
    const std::filesystem::path folder = m_Dir / "unnamed";
    const std::array<std::string_view, 2> names{"", ""};
    const GUID part = Place(folder, ModelGltf(names, 0.5f), "chair.gltf");
    const GUID chair = Resolve(folder / "chair.gltf");
    const std::filesystem::path first = folder / "Materials" / "EmbeddedMaterial_0.material";
    const std::filesystem::path second = folder / "Materials" / "EmbeddedMaterial_1.material";
    ASSERT_EQ(part, Resolve(first)) << "the export wrote another file name";
    EXPECT_EQ(Meta(first, Editor::kModelMaterialIndexMetaKey), "0");
    EXPECT_EQ(Meta(second, Editor::kModelMaterialIndexMetaKey), "1");
    EXPECT_FALSE(Meta(first, Editor::kModelMaterialNameMetaKey).has_value());
    EXPECT_EQ(FileShownFor(folder / "chair.gltf", chair, 0, ""), part);

    const std::filesystem::path renamed = folder / "armchair.gltf";
    std::filesystem::rename(folder / "chair.gltf", renamed);
    AssetRegistry& registry = m_Assets->GetRegistry();
    ASSERT_TRUE(registry.TryRenameAssetPath(folder / "chair.gltf", renamed));
    const std::filesystem::path seat = folder / "Materials" / "Seat.material";
    std::filesystem::rename(first, seat);
    ASSERT_TRUE(registry.TryRenameAssetPath(first, seat));

    EXPECT_EQ(FileShownFor(renamed, chair, 0, ""), part) << "the renamed model lost the file of its unnamed slot";
    EXPECT_EQ(FileShownFor(renamed, chair, 1, ""), Resolve(second));
}

// A material name with a quote, a line break and a non-ASCII letter, as an FBX or .blend model can spell it: the
// project's asset database holds it escaped on the line of the file's record, and a new mount reads it back and finds
// the file of the slot.
TEST_F(ModelMaterialFileNameTests, AMaterialNameWithAnyCharacterGoesThroughSaveAndMount)
{
    const std::filesystem::path folder = m_Dir / "text";
    const std::string name = "Oak \"Dark\"\n\xC3\x89t\xC3\xA9";
    const std::filesystem::path file = folder / "Materials" / "Shelf oak.material";
    WriteText(file, R"({"schemaVersion": 3, "materialName": "Oak", "properties": {"roughness": 0.5}})");
    WriteText(folder / "shelf.gltf", OneMaterialGltf("Oak", 0.5f));
    const GUID shelf = Resolve(folder / "shelf.gltf");
    const GUID fileGuid = Resolve(file);
    ASSERT_TRUE(m_Assets->GetRegistry().SetMetaValue(file, Editor::kModelMaterialNameMetaKey, name));
    ASSERT_TRUE(m_Assets->GetRegistry().SetMetaValue(file, Editor::kModelMaterialMakerMetaKey,
                                                     shelf.ToString().c_str()));
    SaveAndMountAgain();

    const std::string escaped =
        std::string("\"") + Editor::kModelMaterialNameMetaKey + "\":\"Oak \\\"Dark\\\"\\n\xC3\x89t\xC3\xA9\"";
    std::ifstream database(m_Dir / "AssetDatabase.assetdb", std::ios::binary);
    bool recordLine = false;
    for (std::string line; std::getline(database, line);)
        recordLine = recordLine || (line.find(escaped) != std::string::npos &&
                                    line.find(fileGuid.ToString().c_str()) != std::string::npos);
    EXPECT_TRUE(recordLine) << "no line of the asset database holds the record with the name escaped";
    EXPECT_EQ(Meta(file, Editor::kModelMaterialNameMetaKey), name);
    EXPECT_EQ(FileShownFor(folder / "shelf.gltf", shelf, 0, name), fileGuid);
}

namespace
{

// The image `bytes` as a model embeds it, of the type `mimeType`, with the hash that a model load gives it.
EmbeddedImage Picture(std::string_view bytes, std::string_view mimeType)
{
    EmbeddedImage image;
    image.MimeType = std::string(mimeType);
    image.Data = ByteBuffer::CopyOf({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
    image.ContentHash = Hashing::Fnv1a64(bytes.data(), bytes.size());
    return image;
}

// Writes the one picture `bytes` of the model `modelFile` as its placement does, and returns the picture's file. The
// export's session cache skips this step for a model placed again in one session, so the tests call it directly.
std::filesystem::path WritePicture(AssetManager& assets, const std::filesystem::path& modelFile, std::string_view bytes,
                                   std::string_view mimeType = "image/png")
{
    if (!std::filesystem::exists(modelFile))
        WriteText(modelFile, "model");
    const GUID model = assets.ResolveAssetGuid(modelFile);
    EXPECT_FALSE(model.IsNull()) << PathToUtf8(modelFile) << " does not register";
    std::vector<EmbeddedImage> images;
    images.push_back(Picture(bytes, mimeType));
    Editor::FilesMadeByModel made;
    const FlatMap<uint32_t, std::filesystem::path> written =
        Editor::WriteModelPictures(modelFile, model, images, assets, made);
    const std::filesystem::path* file = written.Find(0);
    return file ? *file : std::filesystem::path{};
}

// Moves the file `from` to `to` on disk and in the project, as a rename in the Editor does.
bool RenameModelFile(AssetManager& assets, const std::filesystem::path& from, const std::filesystem::path& to)
{
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    return !ec && assets.RenameAssetPath(from, to);
}

// The .png files of a folder.
int PictureFileCount(const std::filesystem::path& folder)
{
    int count = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        count += LowerCaseExtension(it->path()) == ".png" ? 1 : 0;
    return count;
}

// The names of the files of a folder as the disk spells them, in order.
std::vector<std::string> FileNamesOnDisk(const std::filesystem::path& folder)
{
    std::vector<std::string> names;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        names.push_back(PathToUtf8(it->path().filename()));
    std::sort(names.begin(), names.end());
    return names;
}

// Whether a texture slot of `material` holds the id `texture`.
bool UsesTexture(const MaterialDocument& material, const GUID& texture)
{
    for (const auto& [slot, reference] : material.textures)
    {
        if (reference == texture.ToString())
            return true;
    }
    return false;
}

} // namespace

// Two models of one stem in one folder each keep their own picture: the second gets a file beside the first one's,
// and one line names both files.
TEST_F(ModelMaterialFileNameTests, TwoModelsOfOneStemEachKeepTheirOwnPicture)
{
    const std::filesystem::path folder = m_Dir / "stem";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path glb = WritePicture(*m_Assets, folder / "chair.glb", "GLB PICTURE");
    std::vector<Logger::LogMessage> lines;
    std::filesystem::path fbx;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        fbx = WritePicture(*m_Assets, folder / "chair.fbx", "FBX PICTURE");
    }

    EXPECT_EQ(glb, folder / "textures" / "chair_tex0.png");
    EXPECT_EQ(fbx, folder / "textures" / "chair_tex0 (chair.fbx).png")
        << "the second model shows the first one's picture";
    EXPECT_EQ(ReadText(glb), "GLB PICTURE");
    EXPECT_EQ(ReadText(fbx), "FBX PICTURE");
    EXPECT_EQ(PictureMaker(glb), Resolve(folder / "chair.glb"));
    EXPECT_EQ(PictureMaker(fbx), Resolve(folder / "chair.fbx"));
    EXPECT_TRUE(AnyLineNames(lines, "'chair_tex0 (chair.fbx).png'", "'chair.glb'"))
        << "no line says which picture file was written for the second model and why";
}

// The same model placed again in a later session uses the picture file it made and does not write it again.
TEST_F(ModelMaterialFileNameTests, TheSameModelPlacedAgainUsesItsPictureAndWritesNothing)
{
    const std::filesystem::path folder = m_Dir / "again_picture";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "PICTURE");
    const std::filesystem::file_time_type written =
        std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
    std::filesystem::last_write_time(picture, written);
    SaveAndMountAgain();

    EXPECT_EQ(WritePicture(*m_Assets, folder / "chair.glb", "PICTURE"), picture);
    EXPECT_EQ(std::filesystem::last_write_time(picture), written) << "an unchanged picture was written again";
    EXPECT_EQ(PictureMaker(picture), Resolve(folder / "chair.glb"));
    EXPECT_EQ(PictureFileCount(folder / "textures"), 1);
}

// A model whose picture changed writes the new picture into the file it made, which keeps its id, so each material
// file that uses it shows the new picture.
TEST_F(ModelMaterialFileNameTests, AChangedPictureIsWrittenIntoTheFileOfItsModel)
{
    const std::filesystem::path folder = m_Dir / "changed_picture";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "OLD PICTURE");
    const GUID id = Resolve(picture);
    SaveAndMountAgain();

    EXPECT_EQ(WritePicture(*m_Assets, folder / "chair.glb", "NEW PICTURE"), picture);
    EXPECT_EQ(ReadText(picture), "NEW PICTURE") << "the model's changed picture was not written";
    EXPECT_EQ(Resolve(picture), id);
    EXPECT_EQ(PictureFileCount(folder / "textures"), 1);
}

// A person's picture of the name the model's picture would get is never written: the placed model's material uses a
// picture file of its own beside it.
TEST_F(ModelMaterialFileNameTests, APersonsPictureOfThatNameIsNeverWritten)
{
    const std::filesystem::path folder = m_Dir / "person";
    const std::filesystem::path person = folder / "textures" / "chair_tex0.png";
    WriteText(person, "PERSON");
    const GUID personId = Resolve(person);

    const GUID material = Place(folder, kBarkGltf, "chair.gltf");

    const std::filesystem::path own = folder / "textures" / "chair_tex0 (chair.gltf).png";
    EXPECT_EQ(ReadText(person), "PERSON") << "the person's picture was written over";
    EXPECT_EQ(Resolve(person), personId);
    ASSERT_TRUE(std::filesystem::exists(own)) << "the model got no picture file of its own";
    EXPECT_EQ(ReadText(own), "DUMMY!");
    const std::filesystem::path bark = folder / "Materials" / "Bark.material";
    EXPECT_EQ(material, Resolve(bark));
    EXPECT_TRUE(UsesTexture(LoadMaterial(bark), Resolve(own))) << ReadText(bark);
}

// The longer name of a picture has the name of the model two times. When no system takes a name of that length, the
// placement ends with an Error and the person's picture stays. Only macOS and Linux can fail this test, by no end.
TEST_F(ModelMaterialFileNameTests, APictureWhoseLongerNameIsTooLongIsNotWritten)
{
    const std::filesystem::path folder = m_Dir / "long_name";
    const std::string stem(120, 'c');
    const std::filesystem::path person = folder / "textures" / (stem + "_tex0.png");
    WriteText(person, "PERSON");

    std::vector<Logger::LogMessage> errors;
    std::filesystem::path used;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        used = WritePicture(*m_Assets, folder / (stem + ".glb"), "PICTURE");
    }

    EXPECT_TRUE(used.empty()) << PathToUtf8(used) << " is in use";
    EXPECT_EQ(ReadText(person), "PERSON");
    EXPECT_TRUE(AnyLineNames(errors, "cannot write the embedded texture", stem + ".glb"));
}

// A folder that the user may not search refuses each name: the placement ends with an Error that names the folder.
TEST_F(ModelMaterialFileNameTests, AFolderOfPicturesThatMayNotBeSearchedIsNamedInTheError)
{
    const std::filesystem::path folder = m_Dir / "not_searched";
    const std::filesystem::path pictures = folder / "textures";
    std::filesystem::create_directories(pictures);
    std::filesystem::permissions(pictures, std::filesystem::perms::none);
    const bool isRefused = FileSystem::IsNameTaken(pictures / "Probe.png");

    std::vector<Logger::LogMessage> errors;
    std::filesystem::path used;
    if (isRefused)
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        used = WritePicture(*m_Assets, folder / "chair.glb", "PICTURE");
    }
    std::filesystem::permissions(pictures, std::filesystem::perms::owner_all);
    if (!isRefused)
        GTEST_SKIP() << "this system or this user can search " << PathToUtf8(pictures);

    EXPECT_TRUE(used.empty()) << PathToUtf8(used) << " is in use";
    EXPECT_TRUE(AnyLineNames(errors, "cannot write the embedded texture", "textures"));
}

// A picture that an Editor wrote before the project recorded makers, which holds the model's image, keeps its name and
// id: the model uses it, writes no second file, and the project records the model as its maker.
TEST_F(ModelMaterialFileNameTests, AnUnrecordedPictureOfTheModelKeepsItsNameAndId)
{
    const std::filesystem::path folder = m_Dir / "installed";
    const std::filesystem::path picture = folder / "textures" / "chair_tex0.png";
    WriteText(picture, "DUMMY!");
    const GUID id = Resolve(picture);

    Place(folder, kBarkGltf, "chair.gltf");

    EXPECT_EQ(PictureFileCount(folder / "textures"), 1) << "a second picture file was written";
    EXPECT_EQ(Resolve(picture), id);
    EXPECT_TRUE(UsesTexture(LoadMaterial(folder / "Materials" / "Bark.material"), id));
    EXPECT_EQ(PictureMaker(picture), Resolve(folder / "chair.gltf"));
    EXPECT_TRUE(Meta(picture, Editor::kModelPictureHashMetaKey).has_value())
        << "with no hash record, a later change of the model's picture never reaches the file";
}

// Picture names that differ only in letter case name one file: the second model gets a file of its own.
TEST_F(ModelMaterialFileNameTests, PictureNamesThatDifferInLetterCaseAreOneName)
{
    const std::filesystem::path folder = m_Dir / "picture_case";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path lower = WritePicture(*m_Assets, folder / "chair.glb", "GLB PICTURE");
    const std::filesystem::path upper = WritePicture(*m_Assets, folder / "Chair.fbx", "FBX PICTURE");

    EXPECT_EQ(upper, folder / "textures" / "Chair_tex0 (Chair.fbx).png");
    EXPECT_EQ(ReadText(lower), "GLB PICTURE");
    EXPECT_EQ(ReadText(upper), "FBX PICTURE");
    EXPECT_EQ(PictureFileCount(folder / "textures"), 2);
}

// A model renamed after a save and a new mount uses the picture file it made under its old name, through the list of
// the files the project records it made, and writes no second file.
TEST_F(ModelMaterialFileNameTests, ARenamedModelKeepsThePictureItMade)
{
    const std::filesystem::path folder = m_Dir / "picture_rename";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "PICTURE");
    SaveAndMountAgain();

    const std::filesystem::path renamed = folder / "armchair.glb";
    std::filesystem::rename(folder / "chair.glb", renamed);
    ASSERT_TRUE(m_Assets->GetRegistry().TryRenameAssetPath(folder / "chair.glb", renamed));
    // The list gives the registry's form of the path, whose letter case can differ from the disk's: compare the files.
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::equivalent(WritePicture(*m_Assets, renamed, "PICTURE"), picture, ec))
        << "the renamed model lost its picture";
    EXPECT_EQ(PictureFileCount(folder / "textures"), 1) << "the renamed model wrote a second picture file";

    // The registry's own rename moves no record: the record names the old path, where no model stands, as a record of
    // an Editor before the records followed a rename. The rename's redirect leads it to the model in the next session.
    ASSERT_NE(PictureMaker(picture), m_Assets->GetRegistry().GetDerivedAssetGUID(renamed));
    SaveAndMountAgain();
    EXPECT_TRUE(std::filesystem::equivalent(WritePicture(*m_Assets, renamed, "PICTURE"), picture, ec))
        << "the renamed model lost its picture in the next session";
    EXPECT_EQ(PictureFileCount(folder / "textures"), 1) << "the next session wrote a second picture file";
}

// A picture file that a person painted over after the model wrote it is not written when the model's picture changes:
// the model keeps the file as it is, and one Warning names the file, the model and the fix.
TEST_F(ModelMaterialFileNameTests, APictureAPersonPaintedIsNotWrittenWhenTheModelChanges)
{
    const std::filesystem::path folder = m_Dir / "painted_picture";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "OLD PICTURE");
    SaveAndMountAgain();
    WriteText(picture, "PAINTED");

    std::vector<Logger::LogMessage> lines;
    std::filesystem::path used;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        used = WritePicture(*m_Assets, folder / "chair.glb", "NEW PICTURE");
    }

    EXPECT_EQ(ReadText(picture), "PAINTED") << "the person's painting was written over";
    EXPECT_EQ(used, picture) << "the model no longer uses its picture file";
    EXPECT_EQ(PictureFileCount(folder / "textures"), 1);
    EXPECT_TRUE(AnyLineNames(lines, "'chair_tex0.png'", "'chair.glb'"))
        << "no Warning names the file that kept its picture and the model";
}

// A picture file that already holds the model's changed picture (a merge brought the file of another branch, and the
// hash record of this one) is not written and is not reported: the record takes the new picture's hash.
TEST_F(ModelMaterialFileNameTests, APictureThatAlreadyHoldsTheChangedPictureIsKeptWithNoLine)
{
    const std::filesystem::path folder = m_Dir / "merged_picture";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "OLD PICTURE");
    const std::optional<std::string> oldHash = Meta(picture, Editor::kModelPictureHashMetaKey);
    SaveAndMountAgain();
    WriteText(picture, "NEW PICTURE");

    std::vector<Logger::LogMessage> lines;
    std::filesystem::path used;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        used = WritePicture(*m_Assets, folder / "chair.glb", "NEW PICTURE");
    }

    EXPECT_EQ(used, picture);
    EXPECT_EQ(ReadText(picture), "NEW PICTURE");
    EXPECT_FALSE(AnyLineNames(lines, "'chair_tex0.png'", "'chair.glb'"))
        << "a file that holds the model's picture was reported as changed";
    ASSERT_TRUE(oldHash.has_value());
    EXPECT_NE(Meta(picture, Editor::kModelPictureHashMetaKey), oldHash) << "the record kept the old picture's hash";
}

// A picture file that cannot be written (read-only, or held by version control) and still holds what the model wrote
// stays in use with its record, and one Warning says why it keeps the earlier picture.
TEST_F(ModelMaterialFileNameTests, APictureThatCannotBeWrittenStaysInUse)
{
    const std::filesystem::path folder = m_Dir / "read_only_picture";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "OLD PICTURE");
    const std::optional<std::string> oldHash = Meta(picture, Editor::kModelPictureHashMetaKey);
    SaveAndMountAgain();

    std::vector<Logger::LogMessage> lines;
    std::filesystem::path used;
    {
        const TestUtils::ScopedReadOnlyFile readOnly(picture);
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        used = WritePicture(*m_Assets, folder / "chair.glb", "NEW PICTURE");
    }

    EXPECT_EQ(used, picture) << "a picture file that cannot be written lost its binding";
    EXPECT_EQ(ReadText(picture), "OLD PICTURE");
    EXPECT_EQ(Meta(picture, Editor::kModelPictureHashMetaKey), oldHash);
    EXPECT_TRUE(AnyLineNames(lines, "keeps the earlier picture", "'chair.glb'"))
        << "no Warning says why the picture was not renewed";
}

// A picture file of the model that is gone, with no record of the bytes the model wrote, and that cannot be written
// again is not used: no material refers to a file that is not there.
TEST_F(ModelMaterialFileNameTests, AMissingPictureThatCannotBeWrittenIsNotUsed)
{
    const std::filesystem::path folder = m_Dir / "missing_picture";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "OLD PICTURE");
    ASSERT_TRUE(m_Assets->GetRegistry().RemoveMetaValue(picture, Editor::kModelPictureHashMetaKey));
    std::filesystem::remove(picture);
    (void)m_Assets->GetRegistry().TryUnregisterAssetByPath(picture);
    ASSERT_FALSE(PictureMaker(picture).IsNull()) << "the delete dropped the record, so this test proves nothing";

    std::vector<Logger::LogMessage> errors;
    std::filesystem::path used;
    {
        const ScopedNewFilesDenied denied(folder / "textures");
        ASSERT_TRUE(denied.IsDenied());
        if (std::ofstream(folder / "textures" / "Probe.txt").is_open())
            GTEST_SKIP() << "the user that runs the test can still write " << PathToUtf8(folder / "textures");
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        used = WritePicture(*m_Assets, folder / "chair.glb", "NEW PICTURE");
    }

    EXPECT_TRUE(used.empty()) << "a missing picture file is in use";
    EXPECT_TRUE(AnyLineNames(errors, "cannot write the embedded texture", "chair_tex0.png"));
}

// A model re-exported with a JPEG in place of its PNG gets a new file, its PNG file keeps its bytes, and one line names
// both files.
TEST_F(ModelMaterialFileNameTests, APictureOfAnotherFormatGetsANewFileAndALine)
{
    const std::filesystem::path folder = m_Dir / "format_change";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path png = WritePicture(*m_Assets, folder / "chair.glb", "PNG PICTURE");
    SaveAndMountAgain();

    std::vector<Logger::LogMessage> lines;
    std::filesystem::path jpg;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        jpg = WritePicture(*m_Assets, folder / "chair.glb", "JPEG PICTURE", "image/jpeg");
    }

    EXPECT_EQ(jpg, folder / "textures" / "chair_tex0.jpg") << "the JPEG went into another file";
    EXPECT_EQ(ReadText(png), "PNG PICTURE") << "the PNG file got the JPEG's bytes";
    EXPECT_EQ(ReadText(jpg), "JPEG PICTURE");
    EXPECT_TRUE(AnyLineNames(lines, "'chair_tex0.jpg' is written for 'chair.glb'", "'chair_tex0.png'"))
        << "no line says that a material file keeps the PNG";
}

// A new model at the old path of a renamed model gets a picture file of its own and leaves the renamed model's file.
// The new model gets the id of the old path, so the rename gives the picture's record the id of the new path.
TEST_F(ModelMaterialFileNameTests, ANewModelAtARenamedModelsOldPathLeavesItsPictures)
{
    const std::filesystem::path folder = m_Dir / "old_path_picture";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "CHAIR PICTURE");
    SaveAndMountAgain();
    const std::filesystem::path renamed = folder / "armchair.glb";
    std::filesystem::rename(folder / "chair.glb", renamed);
    ASSERT_TRUE(m_Assets->RenameAssetPath(folder / "chair.glb", renamed));
    SaveAndMountAgain();

    const std::filesystem::path newPicture = WritePicture(*m_Assets, folder / "chair.glb", "NEW CHAIR PICTURE");

    EXPECT_NE(newPicture, picture) << "the new model took the renamed model's picture file";
    EXPECT_EQ(ReadText(picture), "CHAIR PICTURE") << "the new model wrote over the renamed model's picture";
    EXPECT_EQ(WritePicture(*m_Assets, renamed, "CHAIR PICTURE"), picture);
}

// An undone rename gives the picture's record the id of the model's own path again, and a redone rename the id of the
// new path, so the model keeps its picture in that session and in the next.
TEST_F(ModelMaterialFileNameTests, AnUndoneOrRedoneRenameGivesTheRecordTheIdOfTheModelsPath)
{
    const std::filesystem::path folder = m_Dir / "undo_picture";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path chair = folder / "chair.glb";
    const std::filesystem::path armchair = folder / "armchair.glb";
    const std::filesystem::path picture = WritePicture(*m_Assets, chair, "CHAIR PICTURE");
    const GUID chairPathGuid = Resolve(chair);
    {
        Editor::RenameAssetCommand rename(Editor::PlanAssetRename(chair, "armchair"), m_Assets.get(), {});
        rename.Do();
        ASSERT_TRUE(std::filesystem::exists(armchair));
        ASSERT_NE(PictureMaker(picture), chairPathGuid) << "the rename kept the record, so this test proves nothing";
        rename.Undo();
    }
    ASSERT_TRUE(std::filesystem::exists(chair));
    EXPECT_EQ(PictureMaker(picture), chairPathGuid) << "the record still names the id of the renamed path";
    EXPECT_EQ(WritePicture(*m_Assets, chair, "CHAIR PICTURE"), picture);
    SaveAndMountAgain();
    EXPECT_EQ(WritePicture(*m_Assets, chair, "CHAIR PICTURE"), picture) << "the undone rename lost the picture";

    {
        Editor::RenameAssetCommand rename(Editor::PlanAssetRename(chair, "armchair"), m_Assets.get(), {});
        rename.Do();
        rename.Undo();
        rename.Redo();
    }
    ASSERT_TRUE(std::filesystem::exists(armchair));
    EXPECT_EQ(PictureMaker(picture), m_Assets->GetRegistry().GetDerivedAssetGUID(armchair))
        << "the redone rename left the record on the id of the old path";
    EXPECT_EQ(WritePicture(*m_Assets, armchair, "CHAIR PICTURE"), picture);
    SaveAndMountAgain();
    EXPECT_EQ(WritePicture(*m_Assets, armchair, "CHAIR PICTURE"), picture) << "the redone rename lost the picture";
    EXPECT_EQ(PictureFileCount(folder / "textures"), 1);
}

// A model renamed onto the name that another model left in the same session keeps its materials and its pictures, and
// so does the other model, in that session and in the next. In the session the renamed-onto model holds the id of the
// name it took; the records name the path where each model stands.
TEST_F(ModelMaterialFileNameTests, AModelRenamedOntoANameAnotherModelLeftKeepsItsFiles)
{
    const std::filesystem::path folder = m_Dir / "take_name";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path table = folder / "table.gltf";
    const std::filesystem::path bench = folder / "bench.gltf";
    const std::filesystem::path desk = folder / "desk.gltf";
    Place(folder, OneMaterialGltf("Wood", 0.25f), "table.gltf");
    Place(folder, OneMaterialGltf("Wood", 0.75f), "bench.gltf");
    // The bench's picture sorts before the table's, so a table model that lists it as its own takes it.
    const std::filesystem::path tableMaterial = folder / "Materials" / "Wood.material";
    const std::filesystem::path benchMaterial = folder / "Materials" / "Wood (bench.gltf).material";
    ASSERT_TRUE(std::filesystem::exists(benchMaterial));
    const std::filesystem::path tablePicture = WritePicture(*m_Assets, table, "TABLE PICTURE");
    const std::filesystem::path benchPicture = WritePicture(*m_Assets, bench, "BENCH PICTURE");

    ASSERT_TRUE(RenameModelFile(*m_Assets, table, desk));
    ASSERT_TRUE(RenameModelFile(*m_Assets, bench, table));

    for (const char* session : {"in the session", "in the next session"})
    {
        EXPECT_EQ(FileShownFor(desk, Resolve(desk), 0, "Wood"), Resolve(tableMaterial)) << session;
        EXPECT_EQ(FileShownFor(table, Resolve(table), 0, "Wood"), Resolve(benchMaterial)) << session;
        EXPECT_EQ(WritePicture(*m_Assets, desk, "TABLE PICTURE"), tablePicture) << session;
        EXPECT_EQ(WritePicture(*m_Assets, table, "BENCH PICTURE"), benchPicture) << session;
        EXPECT_EQ(ReadText(tablePicture), "TABLE PICTURE") << session;
        EXPECT_EQ(ReadText(benchPicture), "BENCH PICTURE") << session;
        SaveAndMountAgain();
    }
}

// An update by version control gives the table another name and its old name to the bench. The asset database comes with
// the records of after the move, and each model keeps the material file it made.
TEST_F(ModelMaterialFileNameTests, TheModelsThatVersionControlRenamesKeepTheirFiles)
{
    const std::filesystem::path folder = m_Dir / "update";
    const std::filesystem::path table = folder / "table.gltf";
    const std::filesystem::path bench = folder / "bench.gltf";
    const std::filesystem::path desk = folder / "desk.gltf";
    const std::filesystem::path database = m_Dir / "AssetDatabase.assetdb";
    std::filesystem::create_directories(folder);
    Place(folder, OneMaterialGltf("Wood", 0.25f), "table.gltf");
    Place(folder, OneMaterialGltf("Wood", 0.75f), "bench.gltf");
    const std::filesystem::path tableMaterial = folder / "Materials" / "Wood.material";
    const std::filesystem::path benchMaterial = folder / "Materials" / "Wood (bench.gltf).material";
    ASSERT_TRUE(m_Assets->GetRegistry().SaveToFile(database));
    const std::string before = ReadText(database);
    ASSERT_TRUE(RenameModelFile(*m_Assets, table, desk));
    ASSERT_TRUE(RenameModelFile(*m_Assets, bench, table));
    ASSERT_TRUE(m_Assets->GetRegistry().SaveToFile(database));
    const std::string after = ReadText(database);

    // The project of another person, from before the renames.
    m_Assets.reset();
    std::filesystem::rename(table, bench);
    std::filesystem::rename(desk, table);
    WriteText(database, before);
    Mount();
    m_Assets->WaitForStartupScan("project");
    const AssetRegistry& registry = m_Assets->GetRegistry();
    ASSERT_EQ(Maker(benchMaterial), registry.GetDerivedAssetGUID(bench));

    std::filesystem::rename(table, desk);
    std::filesystem::rename(bench, table);
    WriteText(database, after);
    m_Assets->UnregisterAssetPath(bench); // the report of the file system
    EXPECT_EQ(Maker(tableMaterial), registry.GetDerivedAssetGUID(desk));
    EXPECT_EQ(Maker(benchMaterial), registry.GetDerivedAssetGUID(table)) << "the bench lost its file to the desk";
}

// A model renamed onto the name that another model left in an earlier session keeps its files and gets its own new
// files, and so does the other model, in that session and in the next. The other model's old redirect still leads from
// the name's id to it.
TEST_F(ModelMaterialFileNameTests, ANameAnotherModelLeftInAnEarlierSessionKeepsEachModelsFiles)
{
    const std::filesystem::path folder = m_Dir / "take_earlier_name";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path table = folder / "table.gltf";
    const std::filesystem::path bench = folder / "bench.gltf";
    const std::filesystem::path desk = folder / "desk.gltf";
    Place(folder, OneMaterialGltf("Wood", 0.25f), "table.gltf");
    Place(folder, OneMaterialGltf("Wood", 0.75f), "bench.gltf");
    const std::filesystem::path tableMaterial = folder / "Materials" / "Wood.material";
    const std::filesystem::path benchMaterial = folder / "Materials" / "Wood (bench.gltf).material";
    ASSERT_TRUE(std::filesystem::exists(benchMaterial));
    const std::filesystem::path tablePicture = WritePicture(*m_Assets, table, "TABLE PICTURE");

    ASSERT_TRUE(RenameModelFile(*m_Assets, table, desk));
    SaveAndMountAgain();
    {
        const AssetRegistry& registry = m_Assets->GetRegistry();
        const std::vector<GUID> toDesk = registry.FindRedirectsTo(registry.GetDerivedAssetGUID(desk));
        ASSERT_NE(std::find(toDesk.begin(), toDesk.end(), registry.GetDerivedAssetGUID(table)), toDesk.end())
            << "the start retired the redirect of the left name, so this test proves nothing";
    }
    ASSERT_TRUE(RenameModelFile(*m_Assets, bench, table));
    // The bench model makes its picture after it took the name.
    const std::filesystem::path benchPicture = WritePicture(*m_Assets, table, "BENCH PICTURE");
    ASSERT_NE(benchPicture, tablePicture) << "the bench model took the desk model's picture";

    for (const char* session : {"in the session", "in the next session"})
    {
        EXPECT_EQ(PictureMaker(benchPicture), m_Assets->GetRegistry().GetDerivedAssetGUID(table)) << session;
        EXPECT_EQ(FileShownFor(desk, Resolve(desk), 0, "Wood"), Resolve(tableMaterial)) << session;
        EXPECT_EQ(FileShownFor(table, Resolve(table), 0, "Wood"), Resolve(benchMaterial)) << session;
        EXPECT_EQ(WritePicture(*m_Assets, desk, "TABLE PICTURE"), tablePicture) << session;
        EXPECT_EQ(WritePicture(*m_Assets, table, "BENCH PICTURE"), benchPicture) << session;
        EXPECT_EQ(ReadText(tablePicture), "TABLE PICTURE") << session;
        EXPECT_EQ(ReadText(benchPicture), "BENCH PICTURE") << session;
        SaveAndMountAgain();
    }
}

// The line about a taken picture names the model that stands at the path of the picture's record, also when another
// model still holds that path's id in the session.
TEST_F(ModelMaterialFileNameTests, TheLineOfATakenPictureNamesTheModelAtThePathOfItsRecord)
{
    const std::filesystem::path folder = m_Dir / "taken_line";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path table = folder / "table.glb";
    const std::filesystem::path bench = folder / "bench.glb";
    (void)WritePicture(*m_Assets, table, "TABLE PICTURE");
    const std::filesystem::path benchPicture = WritePicture(*m_Assets, bench, "BENCH PICTURE");
    ASSERT_TRUE(RenameModelFile(*m_Assets, table, folder / "desk.glb"));
    ASSERT_TRUE(RenameModelFile(*m_Assets, bench, table));
    ASSERT_EQ(PictureMaker(benchPicture), m_Assets->GetRegistry().GetDerivedAssetGUID(table));

    std::vector<Logger::LogMessage> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        (void)WritePicture(*m_Assets, folder / "bench.fbx", "STOOL PICTURE");
    }
    EXPECT_TRUE(AnyLineNames(lines, "'bench_tex0.png' is the picture of 'table.glb'", "'bench.fbx'"))
        << "the line names the model that holds the id, not the model at its path";
}

// Three renames that swap two models: each model keeps its own materials and pictures, in that session and in the
// next. The second rename gives the bench the table's old path, and the third gives the table the bench's old path.
TEST_F(ModelMaterialFileNameTests, ThreeRenamesThatSwapTwoModelsKeepEachModelsFiles)
{
    const std::filesystem::path folder = m_Dir / "swap";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path table = folder / "table.gltf";
    const std::filesystem::path bench = folder / "bench.gltf";
    const std::filesystem::path spare = folder / "spare.gltf";
    Place(folder, OneMaterialGltf("Wood", 0.25f), "table.gltf");
    Place(folder, OneMaterialGltf("Wood", 0.75f), "bench.gltf");
    const std::filesystem::path tableMaterial = folder / "Materials" / "Wood.material";
    const std::filesystem::path benchMaterial = folder / "Materials" / "Wood (bench.gltf).material";
    ASSERT_TRUE(std::filesystem::exists(benchMaterial));
    const std::filesystem::path tablePicture = WritePicture(*m_Assets, table, "TABLE PICTURE");
    const std::filesystem::path benchPicture = WritePicture(*m_Assets, bench, "BENCH PICTURE");

    ASSERT_TRUE(RenameModelFile(*m_Assets, table, spare));
    ASSERT_TRUE(RenameModelFile(*m_Assets, bench, table));
    ASSERT_TRUE(RenameModelFile(*m_Assets, spare, bench));

    // The table model now stands at bench.gltf, and the bench model at table.gltf.
    for (const char* session : {"in the session", "in the next session"})
    {
        EXPECT_EQ(FileShownFor(bench, Resolve(bench), 0, "Wood"), Resolve(tableMaterial)) << session;
        EXPECT_EQ(FileShownFor(table, Resolve(table), 0, "Wood"), Resolve(benchMaterial)) << session;
        EXPECT_EQ(WritePicture(*m_Assets, bench, "TABLE PICTURE"), tablePicture) << session;
        EXPECT_EQ(WritePicture(*m_Assets, table, "BENCH PICTURE"), benchPicture) << session;
        EXPECT_EQ(ReadText(tablePicture), "TABLE PICTURE") << session;
        EXPECT_EQ(ReadText(benchPicture), "BENCH PICTURE") << session;
        SaveAndMountAgain();
    }
}

// A material and a picture that a renamed model makes in the same session name the model's new path, so a new model
// saved under the old name makes files of its own and leaves those, in that session and in the next.
TEST_F(ModelMaterialFileNameTests, FilesMadeAfterARenameAreLeftByANewModelAtTheOldName)
{
    const std::filesystem::path folder = m_Dir / "made_after_rename";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path chair = folder / "chair.gltf";
    const std::filesystem::path armchair = folder / "armchair.gltf";
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    WriteText(chair, OneMaterialGltf("Wood", 0.25f));
    ASSERT_FALSE(Resolve(chair).IsNull());
    ASSERT_TRUE(RenameModelFile(*m_Assets, chair, armchair));

    // The placement writes the file before the lookup: an assertion leaves the order of its two values open.
    const GUID armchairMaterial = Place(folder, OneMaterialGltf("Wood", 0.25f), "armchair.gltf");
    ASSERT_EQ(armchairMaterial, Resolve(wood));
    const std::filesystem::path picture = WritePicture(*m_Assets, armchair, "ARMCHAIR PICTURE");
    const GUID armchairPathGuid = m_Assets->GetRegistry().GetDerivedAssetGUID(armchair);
    EXPECT_EQ(Maker(wood), armchairPathGuid);
    EXPECT_EQ(PictureMaker(picture), armchairPathGuid);
    const GUID newMaterial = Place(folder, OneMaterialGltf("Wood", 0.75f), "chair.gltf");
    const std::filesystem::path newPicture = WritePicture(*m_Assets, chair, "NEW CHAIR PICTURE");

    for (const char* session : {"in the session", "in the next session"})
    {
        EXPECT_NE(newMaterial, Resolve(wood)) << session << ": the new model took the renamed model's material";
        EXPECT_FLOAT_EQ(Roughness(LoadMaterial(wood)), 0.25f) << session;
        EXPECT_NE(newPicture, picture) << session << ": the new model took the renamed model's picture";
        EXPECT_EQ(ReadText(picture), "ARMCHAIR PICTURE") << session;
        EXPECT_EQ(ReadText(newPicture), "NEW CHAIR PICTURE") << session;
        SaveAndMountAgain();
        EXPECT_EQ(FileShownFor(armchair, Resolve(armchair), 0, "Wood"), Resolve(wood)) << session;
        EXPECT_EQ(FileShownFor(chair, Resolve(chair), 0, "Wood"), newMaterial) << session;
        EXPECT_EQ(WritePicture(*m_Assets, armchair, "ARMCHAIR PICTURE"), picture) << session;
        EXPECT_EQ(WritePicture(*m_Assets, chair, "NEW CHAIR PICTURE"), newPicture) << session;
    }
}

// A model is placed and then renamed. A new model placed under the old name in the same session makes its own material
// and leaves the renamed model's file.
TEST_F(ModelMaterialFileNameTests, ANewModelAtThePathOfAPlacedAndRenamedModelMakesItsOwnMaterial)
{
    const Editor::ExportedMaterialsWatch watch = Editor::WatchExportedMaterials(*m_Assets);
    const std::filesystem::path folder = m_Dir / "placed_then_renamed";
    const std::filesystem::path chair = folder / "chair.gltf";
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    const GUID chairMaterial = Place(folder, OneMaterialGltf("Wood", 0.25f), "chair.gltf");
    ASSERT_EQ(chairMaterial, Resolve(wood));
    ASSERT_TRUE(RenameModelFile(*m_Assets, chair, folder / "armchair.gltf"));

    const GUID newMaterial = Place(folder, OneMaterialGltf("Wood", 0.75f), "chair.gltf");
    EXPECT_NE(newMaterial, Resolve(wood)) << "the new model took the renamed model's material";
    EXPECT_FLOAT_EQ(Roughness(LoadMaterial(wood)), 0.25f);
    EXPECT_EQ(FileShownFor(folder / "armchair.gltf", Resolve(folder / "armchair.gltf"), 0, "Wood"), Resolve(wood));
}

// A model is placed and then its folder moves. A new model placed at the model's old path in the same session makes
// its own material and leaves the moved model's file.
TEST_F(ModelMaterialFileNameTests, ANewModelAtThePathOfAPlacedModelWhoseFolderMovedMakesItsOwnMaterial)
{
    const Editor::ExportedMaterialsWatch watch = Editor::WatchExportedMaterials(*m_Assets);
    const std::filesystem::path room = m_Dir / "placed_then_moved" / "room";
    const std::filesystem::path hall = m_Dir / "placed_then_moved" / "hall";
    const GUID chairMaterial = Place(room, OneMaterialGltf("Wood", 0.25f), "chair.gltf");
    ASSERT_EQ(chairMaterial, Resolve(room / "Materials" / "Wood.material"));
    ASSERT_TRUE(RenameModelFile(*m_Assets, room, hall));

    // A file made at the old path takes the id that the moved file had: compare with the ids after the placement.
    const GUID newMaterial = Place(room, OneMaterialGltf("Wood", 0.75f), "chair.gltf");
    EXPECT_NE(newMaterial, Resolve(hall / "Materials" / "Wood.material"))
        << "the new model took the moved model's material";
    EXPECT_FLOAT_EQ(Roughness(LoadMaterial(hall / "Materials" / "Wood.material")), 0.25f);
}

// A record that names the id the model holds in its session, not the id of its path, gets the id of the new path on a
// rename too, so a new model saved under the name of that id leaves the file, in that session and in the next.
TEST_F(ModelMaterialFileNameTests, ARecordOfTheSessionIdIsLeftByANewModelAfterARename)
{
    const std::filesystem::path folder = m_Dir / "session_id_record";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path chair = folder / "chair.glb";
    const std::filesystem::path armchair = folder / "armchair.glb";
    const std::filesystem::path stool = folder / "stool.glb";
    const std::filesystem::path picture = WritePicture(*m_Assets, chair, "CHAIR PICTURE");
    // The registry's own rename moves no record, so the record names the id that the model keeps in this session.
    std::filesystem::rename(chair, armchair);
    ASSERT_TRUE(m_Assets->GetRegistry().TryRenameAssetPath(chair, armchair));
    ASSERT_EQ(PictureMaker(picture), Resolve(armchair));
    ASSERT_TRUE(RenameModelFile(*m_Assets, armchair, stool));
    EXPECT_EQ(PictureMaker(picture), m_Assets->GetRegistry().GetDerivedAssetGUID(stool));

    const std::filesystem::path newPicture = WritePicture(*m_Assets, chair, "NEW CHAIR PICTURE");
    std::error_code ec;
    for (const char* session : {"in the session", "in the next session"})
    {
        EXPECT_FALSE(std::filesystem::equivalent(newPicture, picture, ec))
            << session << ": the new model took the renamed model's picture";
        EXPECT_EQ(ReadText(picture), "CHAIR PICTURE") << session;
        EXPECT_TRUE(std::filesystem::equivalent(WritePicture(*m_Assets, stool, "CHAIR PICTURE"), picture, ec))
            << session;
        SaveAndMountAgain();
    }
}

// A moved folder gives the record of each file that its model made the id of the model's new path, so a new model at
// the old path of the model gets a picture file of its own and leaves the moved model's file.
TEST_F(ModelMaterialFileNameTests, AMovedFolderGivesTheRecordsTheIdOfTheModelsNewPath)
{
    const std::filesystem::path room = m_Dir / "moved_folder" / "room";
    const std::filesystem::path hall = m_Dir / "moved_folder" / "hall";
    std::filesystem::create_directories(room / "textures");
    const std::filesystem::path made = WritePicture(*m_Assets, room / "chair.glb", "CHAIR PICTURE");
    ASSERT_TRUE(RenameModelFile(*m_Assets, room, hall));
    const std::filesystem::path picture = hall / made.lexically_relative(room);
    ASSERT_EQ(ReadText(picture), "CHAIR PICTURE");
    EXPECT_EQ(PictureMaker(picture), m_Assets->GetRegistry().GetDerivedAssetGUID(hall / "chair.glb"))
        << "the folder move left the record on the id of the old path";
    SaveAndMountAgain();

    std::filesystem::create_directories(room / "textures");
    const std::filesystem::path newPicture = WritePicture(*m_Assets, room / "chair.glb", "NEW CHAIR PICTURE");

    EXPECT_NE(newPicture, picture) << "the new model took the moved model's picture file";
    EXPECT_EQ(ReadText(picture), "CHAIR PICTURE") << "the new model wrote over the moved model's picture";
}

// The rename of a model that made no file writes no record: it moves the change count of the records as much as the
// rename of a like model with no subscriber, and the record of another model's picture stays.
TEST_F(ModelMaterialFileNameTests, TheRenameOfAModelThatMadeNoFileWritesNoRecord)
{
    const std::filesystem::path folder = m_Dir / "no_record";
    std::filesystem::create_directories(folder / "textures");
    const std::filesystem::path picture = WritePicture(*m_Assets, folder / "chair.glb", "CHAIR PICTURE");
    const GUID chair = PictureMaker(picture);
    for (const char* model : {"table.glb", "stool.glb"})
    {
        WriteText(folder / model, "model");
        ASSERT_FALSE(Resolve(folder / model).IsNull());
    }
    AssetRegistry& registry = m_Assets->GetRegistry();

    m_MadeFileRecords.Reset();
    std::filesystem::rename(folder / "table.glb", folder / "desk.glb");
    uint64 before = registry.GetMetaValueChangeCount();
    ASSERT_TRUE(m_Assets->RenameAssetPath(folder / "table.glb", folder / "desk.glb"));
    const uint64 withoutSubscriber = registry.GetMetaValueChangeCount() - before;
    m_MadeFileRecords = Editor::KeepRecordsOfMadeFiles(*m_Assets);
    std::filesystem::rename(folder / "stool.glb", folder / "bench.glb");
    before = registry.GetMetaValueChangeCount();
    ASSERT_TRUE(m_Assets->RenameAssetPath(folder / "stool.glb", folder / "bench.glb"));

    EXPECT_EQ(registry.GetMetaValueChangeCount() - before, withoutSubscriber) << "the rename wrote a record";
    EXPECT_EQ(PictureMaker(picture), chair) << "the rename wrote the record of another model's picture";
}

// A model moved to another folder finds its files by their records, and gets them as the disk spells them. A write
// keeps the names on the disk.
TEST_F(ModelMaterialFileNameTests, TheFilesOfAMovedModelKeepTheLetterCaseOfTheirNames)
{
    const std::filesystem::path folder = m_Dir / "Props";
    std::filesystem::create_directories(folder / "Textures");
    std::filesystem::create_directories(folder / "Old");
    const std::filesystem::path chair = folder / "Chair.gltf";
    const std::filesystem::path moved = folder / "Old" / "Chair.gltf";
    const std::filesystem::path wood = folder / "Materials" / "Wood.material";
    const std::filesystem::path picture = folder / "Textures" / "Chair_tex0.png";
    Place(folder, OneMaterialGltf("Wood", 0.25f), "Chair.gltf");
    WritePicture(*m_Assets, chair, "CHAIR PICTURE");
    ASSERT_EQ(FileNamesOnDisk(folder / "Materials"), std::vector<std::string>{"Wood.material"});
    ASSERT_EQ(FileNamesOnDisk(folder / "Textures"), std::vector<std::string>{"Chair_tex0.png"});
    ASSERT_TRUE(RenameModelFile(*m_Assets, chair, moved));

    for (const char* session : {"in the session", "in the next session"})
    {
        EXPECT_EQ(PathShownFor(moved, Resolve(moved), 0, "Wood"), wood) << session;
        EXPECT_EQ(WritePicture(*m_Assets, moved, session), picture) << session;
        EXPECT_EQ(ReadText(picture), session);
        EXPECT_EQ(FileNamesOnDisk(folder / "Materials"), std::vector<std::string>{"Wood.material"}) << session;
        EXPECT_EQ(FileNamesOnDisk(folder / "Textures"), std::vector<std::string>{"Chair_tex0.png"}) << session;
        SaveAndMountAgain();
    }
}

// Of two files recorded for one slot (a merge of two versions of the asset database), the one in the model's material
// folder wins over one in a folder that sorts first.
TEST_F(ModelMaterialFileNameTests, OfTwoFilesRecordedForOneSlotTheOneBesideTheModelWins)
{
    const std::filesystem::path shop = m_Dir / "Shop";
    std::filesystem::create_directories(shop);
    Place(shop, OneMaterialGltf("Wood", 0.25f), "Stool.gltf");
    const std::string document = ReadText(shop / "Materials" / "Wood.material");
    const std::filesystem::path chair = m_Dir / "Room" / "Chair.gltf";
    WriteText(chair, OneMaterialGltf("Wood", 0.25f));
    ASSERT_FALSE(Resolve(chair).IsNull());
    const std::string maker(m_Assets->GetRegistry().GetDerivedAssetGUID(chair).ToString().c_str());
    const std::filesystem::path beside = m_Dir / "Room" / "Materials" / "Wood (old).material";
    // The registry lists files by their ids, not in the order they came in. Copies in folders that sort before the file
    // beside the chair, listed before it and after it, make the rule decide, not the order.
    std::vector<std::filesystem::path> files{beside};
    for (const char* folder : {"Attic", "Barn", "Cellar", "Den", "Hall", "Loft", "Mill", "Porch"})
        files.push_back(m_Dir / folder / "Wood.material");
    std::vector<GUID> copies;
    for (const std::filesystem::path& file : files)
    {
        std::filesystem::create_directories(file.parent_path());
        WriteText(file, document);
        const GUID id = Resolve(file);
        ASSERT_FALSE(id.IsNull());
        if (file != beside)
            copies.push_back(id);
        ASSERT_TRUE(m_Assets->GetRegistry().SetMetaValue(file, Editor::kModelMaterialNameMetaKey, "Wood"));
        ASSERT_TRUE(m_Assets->GetRegistry().SetMetaValue(file, Editor::kModelMaterialMakerMetaKey, maker));
    }
    bool besideListed = false;
    bool copyBefore = false;
    bool copyAfter = false;
    for (const AssetIndexRecord& record : m_Assets->GetRegistry().GetAssetIndexSnapshot())
    {
        if (record.Guid == Resolve(beside))
            besideListed = true;
        else if (std::find(copies.begin(), copies.end(), record.Guid) != copies.end())
            (besideListed ? copyAfter : copyBefore) = true;
    }
    ASSERT_TRUE(copyBefore && copyAfter) << "name the copies so that the registry lists one on each side of the file "
                                            "beside the chair";

    for (const char* session : {"in the session", "in the next session"})
    {
        EXPECT_EQ(PathShownFor(chair, Resolve(chair), 0, "Wood"), beside) << session;
        SaveAndMountAgain();
    }
}
