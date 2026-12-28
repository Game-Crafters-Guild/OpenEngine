// The files a model reads besides itself ship with it. The export walks the model's dependency
// edges, so each file that the model's load opens must be an edge of the model.

#include "Assets/AssetLoadStep.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/ModelAsset.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Core/EngineLoggerBridge.h"
#include "Engine/Build/AssetCollector.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "ScopedShippedContent.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

void WriteTextFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
}

// One triangle whose 36 bytes of positions are in the external buffer Hero.bin.
constexpr const char* kHeroGltf = R"({"asset": {"version": "2.0"},
  "buffers": [{"byteLength": 36, "uri": "Hero.bin"}],
  "bufferViews": [{"buffer": 0, "byteLength": 36}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                 "min": [0, 0, 0], "max": [1, 1, 0]}],
  "images": [{"uri": "Hero_albedo.png"}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
  "nodes": [{"mesh": 0}], "scenes": [{"nodes": [0]}], "scene": 0})";

const AssetManifestEntry* FindByOutputPath(const AssetManifest& manifest, const std::string& outputPath)
{
    for (const AssetManifestEntry& entry : manifest.entries)
        if (PathToUtf8(entry.outputPath) == outputPath)
            return &entry;
    return nullptr;
}

// The files a model load's step names after it read the model's `bytes` (ModelAsset::NextLoadStep).
Vector<AssetLoadFile> HeroLoadStepFiles(const AssetManager& assetManager, const std::vector<uint8>& bytes,
                                        const fs::path& model)
{
    AssetMetadata metadata;
    metadata.Path = model;
    AssetLoadState state;
    state.AssetBytes = ByteBuffer::CopyOf(bytes);
    return ModelAsset::NextLoadStep(metadata, state, assetManager.GetRegistry()).Files;
}

class ModelReferenceCollection : public ::testing::Test
{
  protected:
    void SetUp() override { fs::create_directories(m_ProjectAssets); }

    void TearDown() override { m_AssetManager.Shutdown(); }

    void Mount()
    {
        ASSERT_TRUE(m_AssetManager.Initialize(m_ProjectAssets, nullptr,
                                              m_Root.Path() / "project" / "AssetDatabase.assetdb",
                                              m_Root.Path() / "project" / ".Cache" / "AssetDatabase"));
        m_AssetManager.WaitForStartupScan();
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_model_reference_collect")};
    const fs::path m_ProjectAssets = m_Root.Path() / "project" / "Assets";
    AssetManager m_AssetManager;
};

} // namespace

TEST_F(ModelReferenceCollection, GltfExternalBufferShipsWithItsModelAndTheModelLoadsFromTheShippedFiles)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    WriteTextFile(heroDir / "Hero.gltf", kHeroGltf);
    WriteTextFile(heroDir / "Hero2.gltf", kHeroGltf);
    const float positions[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::ofstream(heroDir / "Hero.bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(positions), sizeof(positions));
    WriteTextFile(heroDir / "Hero_albedo.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene", "[scene name=\"Field\" version=1]\n");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroDir / "Hero.gltf");
    ASSERT_FALSE(heroGuid.IsNull());
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "[resource id=\"hero\" path=\"Models/Hero/Hero.gltf\" guid=\"" + heroGuid.ToString() + "\"]\n");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});

    ASSERT_NE(manifest.FindByGuid(heroGuid), nullptr) << "the model the scene names did not ship";
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero_albedo.png"), nullptr)
        << "the image the model names did not ship";
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero.bin"), nullptr)
        << "the external buffer the model reads did not ship";
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Scenes/Field.scene"), nullptr) << "the scene did not ship";
    EXPECT_EQ(manifest.entries.size(), 4u) << "the export ships the scene, the model, its buffer and its image only";
    EXPECT_TRUE(manifest.unresolvedDependencies.empty());

    // A second model in the same folder that names the same image and buffer: each file ships once.
    const GUID hero2Guid = m_AssetManager.GetRegistry().GetAssetGUID(heroDir / "Hero2.gltf");
    ASSERT_FALSE(hero2Guid.IsNull());
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "[resource id=\"hero\" path=\"Models/Hero/Hero.gltf\" guid=\"" + heroGuid.ToString() + "\"]\n"
                  "[resource id=\"hero2\" path=\"Models/Hero/Hero2.gltf\" guid=\"" + hero2Guid.ToString() + "\"]\n");
    const AssetManifest both = AssetCollector(m_AssetManager).CollectFromScenes({"Scenes/Field.scene"});
    ASSERT_NE(both.FindByGuid(hero2Guid), nullptr) << "the second model the scene names did not ship";
    EXPECT_EQ(both.entries.size(), 5u) << "an image or a buffer that two models name ships once";

    // The shipped files alone, at their output paths: the model loads from them.
    const fs::path shipped = m_Root.Path() / "shipped";
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        fs::create_directories((shipped / entry.outputPath).parent_path());
        fs::copy_file(entry.sourcePath, shipped / entry.outputPath, fs::copy_options::overwrite_existing);
    }
    ModelAsset model(GUID::Generate(), shipped / "Assets" / "Models" / "Hero" / "Hero.gltf");
    EXPECT_TRUE(model.Load()) << "the model does not load from the shipped files";
}

namespace
{

// One triangle with a Phong material whose diffuse map names hero_albedo.png. The file is not beside the
// model: the load's name walk finds it in the sibling folder Models/Textures.
constexpr const char* kHeroFbx = R"(; FBX 7.5.0 project file
FBXHeaderExtension:  {
	FBXHeaderVersion: 1003
	FBXVersion: 7500
}
Objects:  {
	Geometry: 3000, "Geometry::Triangle", "Mesh" {
		Vertices: *9 {
			a: 1,0,0,0,1,0,0,0,1
		}
		PolygonVertexIndex: *3 {
			a: 0,1,-3
		}
		GeometryVersion: 124
	}
	Model: 2000, "Model::Hero", "Mesh" {
		Version: 232
	}
	Material: 100, "Material::Hero", "" {
		Version: 102
		ShadingModel: "phong"
	}
	Texture: 300, "Texture::Albedo", "" {
		Type: "TextureVideoClip"
		FileName: "hero_albedo.png"
		RelativeFilename: "hero_albedo.png"
	}
}
Connections:  {
	C: "OO",2000,0
	C: "OO",3000,2000
	C: "OO",100,2000
	C: "OP",300,100, "DiffuseColor"
}
)";

// kHeroFbx with its texture named by the exported path `texture`.
std::string HeroFbxNamingTexture(const fs::path& texture)
{
    std::string document = kHeroFbx;
    const std::string fileName = "FileName: \"hero_albedo.png\"";
    document.replace(document.find(fileName), fileName.size(), "FileName: \"" + PathToUtf8(texture) + "\"");
    return document;
}

} // namespace

// The texture ships as its texture asset: the export's cook ships its cooked payload, which the model in the package
// loads by its GUID. The source ships only when the load reads it (PackagedTextureExportTest).
TEST_F(ModelReferenceCollection, FbxTextureInASiblingFolderShipsWithItsModelAsItsTextureAsset)
{
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, kHeroFbx);
    const fs::path texture = m_ProjectAssets / "Models" / "Textures" / "hero_albedo.png";
    WriteTextFile(texture, "TEXTURE");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene", "[scene name=\"Field\" version=1]\n");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroFbx);
    ASSERT_FALSE(heroGuid.IsNull());
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "[resource id=\"hero\" path=\"Models/Hero/hero.fbx\" guid=\"" + heroGuid.ToString() + "\"]\n");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});

    ASSERT_NE(manifest.FindByGuid(heroGuid), nullptr) << "the model the scene names did not ship";
    const AssetManifestEntry* shipped = FindByOutputPath(manifest, "Assets/Models/Textures/hero_albedo.png");
    ASSERT_NE(shipped, nullptr) << "the texture the model's material binds did not ship";
    EXPECT_EQ(shipped->type, AssetType::Texture) << "the texture does not ship as the texture asset that the cook bakes";
    EXPECT_EQ(shipped->guid, m_AssetManager.GetRegistry().GetAssetGUID(texture));
}

namespace
{

// The glTF of kHeroGltf beside its 36-byte buffer Hero.bin.
void WriteHeroGltf(const fs::path& model, const std::string& document)
{
    WriteTextFile(model, document);
    const float positions[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::ofstream(model.parent_path() / "Hero.bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(positions), sizeof(positions));
}

// A .glb of one JSON chunk and no BIN chunk: every buffer it names is an external file.
std::string GlbOf(std::string json)
{
    json.resize((json.size() + 3) / 4 * 4, ' ');
    const uint32_t header[] = {0x46546C67u, 2u, static_cast<uint32_t>(20 + json.size()),
                               static_cast<uint32_t>(json.size()), 0x4E4F534Au};
    return std::string(reinterpret_cast<const char*>(header), sizeof(header)) + json;
}

// An empty scene Scenes/Field.scene, written before the mount so that the startup scan registers it.
void WriteEmptyScene(const fs::path& projectAssets)
{
    WriteTextFile(projectAssets / "Scenes" / "Field.scene", "[scene name=\"Field\" version=1]\n");
}

// The manifest of an export of the scene of WriteEmptyScene, set to name the model at `model` (relative to the
// assets folder).
AssetManifest CollectSceneNaming(AssetManager& assets, const fs::path& projectAssets, const std::string& model)
{
    const GUID guid = assets.GetRegistry().GetAssetGUID(projectAssets / PathFromUtf8(model));
    EXPECT_FALSE(guid.IsNull()) << "the model did not register";
    WriteTextFile(projectAssets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "[resource id=\"hero\" path=\"" + model + "\" guid=\"" + guid.ToString() + "\"]\n");
    AssetCollector collector(assets);
    return collector.CollectFromScenes({"Scenes/Field.scene"});
}

// The shipped files alone, copied to their output paths under `shipped`.
void CopyShipped(const AssetManifest& manifest, const fs::path& shipped)
{
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        fs::create_directories((shipped / entry.outputPath).parent_path());
        fs::copy_file(entry.sourcePath, shipped / entry.outputPath, fs::copy_options::overwrite_existing);
    }
}

// Collects warnings that name a given text. The Engine library logs through its own Logger state.
class WarningCapture
{
  public:
    explicit WarningCapture(std::string needle)
    {
        Logger::Log::RedirectToSharedState(GameEngine::GetEngineLoggerState());
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        sink->RegisterCallback([state = m_State, needle = std::move(needle)](const Logger::LogMessage& msg) {
            if (msg.Level == Logger::LogLevel::Warning && msg.Message.find(needle) != std::string::npos)
            {
                std::lock_guard lock(state->Mutex);
                state->Messages.push_back(std::string(msg.Message));
            }
        });
        Logger::Log::AddSink(std::move(sink));
    }

    std::vector<std::string> Messages() const
    {
        Logger::Log::Flush();
        std::lock_guard lock(m_State->Mutex);
        return m_State->Messages;
    }

  private:
    struct State
    {
        std::mutex Mutex;
        std::vector<std::string> Messages;
    };
    std::shared_ptr<State> m_State = std::make_shared<State>();
};

} // namespace

TEST_F(ModelReferenceCollection, GltfImageThatTheLoadReadsShipsAndNotASameNamedFileAtTheProjectRoot)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    WriteHeroGltf(heroDir / "Hero.gltf", kHeroGltf);
    WriteTextFile(heroDir / "Hero_albedo.png", "SIBLING");
    WriteTextFile(m_ProjectAssets / "Hero_albedo.png", "ROOT");
    WriteEmptyScene(m_ProjectAssets);
    Mount();
    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Hero/Hero.gltf");

    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero_albedo.png"), nullptr)
        << "the image beside the model, which the load reads, did not ship";
    EXPECT_EQ(FindByOutputPath(manifest, "Assets/Hero_albedo.png"), nullptr)
        << "a same-named file at the project root shipped in place of the model's image";

    CopyShipped(manifest, m_Root.Path() / "shipped");
    ModelAsset model(GUID::Generate(), m_Root.Path() / "shipped" / "Assets" / "Models" / "Hero" / "Hero.gltf");
    ASSERT_TRUE(model.Load());
    bool readImage = false;
    for (const EmbeddedImage& image : model.GetEmbeddedImages())
        readImage |= std::string(reinterpret_cast<const char*>(image.Data.Data()), image.Data.Size()) == "SIBLING";
    EXPECT_TRUE(readImage) << "the model does not read its image from the shipped files";
}

// The slot table is an import setting, so the model file does not name the material that the table assigns.
TEST_F(ModelReferenceCollection, AMaterialThatOnlyTheSlotTableOfItsModelNamesShipsWithItsTexture)
{
    const fs::path tree = m_ProjectAssets / "Models" / "Tree.gltf";
    WriteTextFile(tree, R"({"asset": {"version": "2.0"}, "materials": [{"name": "Bark"}]})");
    const fs::path oak = m_ProjectAssets / "Materials" / "Oak.material";
    WriteTextFile(oak, R"({"schemaVersion": 3, "materialName": "Oak", "textures": {"Albedo": "Materials/Oak.png"}})");
    WriteTextFile(m_ProjectAssets / "Materials" / "Oak.png", "PNGDATA");
    WriteEmptyScene(m_ProjectAssets);
    Mount();
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    ASSERT_TRUE(registry.SetMetaValue(tree, kModelMaterialSlotsMetaKey,
                                      "[(\"Bark\", 0, [guid=\"" + registry.GetAssetGUID(oak).ToString() + "\"])]"));
    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Tree.gltf");

    ASSERT_NE(FindByOutputPath(manifest, "Assets/Models/Tree.gltf"), nullptr) << "the model did not ship";
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Materials/Oak.material"), nullptr)
        << "the material that the slot table assigns did not ship";
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Materials/Oak.png"), nullptr)
        << "the texture of that material did not ship";
}

// The LOD models that a person selects in the Model Inspector are import settings of the model.
TEST_F(ModelReferenceCollection, TheLodModelsOfAModelShipWithIt)
{
    const fs::path models = m_ProjectAssets / "Models";
    constexpr const char* kTriangle = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
    for (const char* name : {"Tree.obj", "TreeLow.obj", "TreeFar.obj"})
        WriteTextFile(models / name, kTriangle);
    WriteEmptyScene(m_ProjectAssets);
    Mount();
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    ASSERT_TRUE(SaveLodSlotRef(registry, models / "Tree.obj", 1u, registry.GetAssetGUID(models / "TreeLow.obj"), {}));
    ASSERT_TRUE(SaveLodSlotRef(registry, models / "Tree.obj", 2u, registry.GetAssetGUID(models / "TreeFar.obj"), {}));
    const AssetManifest filled = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Tree.obj");
    EXPECT_NE(FindByOutputPath(filled, "Assets/Models/TreeLow.obj"), nullptr) << "the model of LOD1 did not ship";
    EXPECT_NE(FindByOutputPath(filled, "Assets/Models/TreeFar.obj"), nullptr) << "the model of LOD2 did not ship";

    // An empty LOD1 ends the chain, so the game does not use the model of LOD2.
    ASSERT_TRUE(SaveLodSlotRef(registry, models / "Tree.obj", 1u, GUID::Null(), {}));
    const AssetManifest cleared = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Tree.obj");
    EXPECT_NE(FindByOutputPath(cleared, "Assets/Models/Tree.obj"), nullptr) << "the model did not ship";
    EXPECT_EQ(FindByOutputPath(cleared, "Assets/Models/TreeFar.obj"), nullptr) << "a model after an empty slot shipped";
}

TEST_F(ModelReferenceCollection, GltfImageThatIsNotThereGivesOneWarningThatNamesTheModelAndTheImage)
{
    WriteHeroGltf(m_ProjectAssets / "Models" / "Hero" / "Hero.gltf", kHeroGltf);
    WarningCapture warnings("Hero_albedo.png");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(m_ProjectAssets / "Models" / "Hero" / "Hero.gltf");
    ASSERT_FALSE(heroGuid.IsNull());
    (void)m_AssetManager.GetRegistry().GetDependencies(heroGuid);

    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a missing image of a model gives one warning";
    EXPECT_NE(messages[0].find("Hero.gltf"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("names the image 'Hero_albedo.png'"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("Put the file at '" + PathToUtf8(fs::weakly_canonical(m_ProjectAssets)) +
                               "/Models/Hero/Hero_albedo.png'"),
              std::string::npos)
        << messages[0];
}

TEST_F(ModelReferenceCollection, GltfImageNamedByAUrlOrAnAbsolutePathIsNotReadAndGivesOneWarningEach)
{
    // A file outside the project that the absolute URI names: a read of it shows in the loaded images.
    const fs::path outside = m_Root.Path() / "outside" / "Secret.png";
    WriteTextFile(outside, "SECRET");
    // A URI with a leading separator and no drive. On Windows it is not absolute, and a join puts it on the
    // model's drive, where this file is. On macOS and Linux it is one more absolute path.
    const fs::path rooted = m_Root.Path() / "outside" / "Rooted.png";
    WriteTextFile(rooted, "ROOTED");
    const std::string rootedUri = "/" + PathToUtf8(rooted.relative_path());
    const std::string url = "https://example.com/Hero_albedo.png";
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    std::string document = kHeroGltf;
    document.replace(document.find(images), images.size(),
                     R"([{"uri": ")" + url + R"("}, {"uri": ")" + PathToUtf8(outside) + R"("}, {"uri": ")" +
                         rootedUri + R"("}])");
    const fs::path heroGltf = m_ProjectAssets / "Models" / "Hero" / "Hero.gltf";
    WriteHeroGltf(heroGltf, document);
    WarningCapture warnings("which is a URL or an absolute path");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroGltf);
    ASSERT_FALSE(heroGuid.IsNull());
    (void)m_AssetManager.GetRegistry().GetDependencies(heroGuid);

    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 3u) << "each image named by a URL or a path with a root gives one warning";
    EXPECT_NE(messages[0].find("names the image '" + url + "'"), std::string::npos) << messages[0];
    EXPECT_NE(messages[1].find("names the image '" + PathToUtf8(outside) + "'"), std::string::npos) << messages[1];
    EXPECT_NE(messages[2].find("names the image '" + rootedUri + "'"), std::string::npos) << messages[2];

    ModelAsset model(GUID::Generate(), heroGltf);
    ASSERT_TRUE(model.Load());
    for (const EmbeddedImage& image : model.GetEmbeddedImages())
    {
        const std::string bytes(reinterpret_cast<const char*>(image.Data.Data()), image.Data.Size());
        EXPECT_NE(bytes, "SECRET") << "the load read a file outside the project that an absolute image URI names";
        EXPECT_NE(bytes, "ROOTED") << "the load read a file that a URI with a leading separator names";
    }
}

TEST_F(ModelReferenceCollection, ModelThatReadsAFileOutsideTheProjectGivesOneWarningThatNamesTheModelAndTheFile)
{
    // Hero.gltf is four folders below the temporary root: the image URI climbs out of the project.
    WriteTextFile(m_Root.Path() / "outside" / "Leak.png", "LEAK");
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    std::string document = kHeroGltf;
    document.replace(document.find(images), images.size(), R"([{"uri": "../../../../outside/Leak.png"}])");
    const fs::path heroGltf = m_ProjectAssets / "Models" / "Hero" / "Hero.gltf";
    WriteHeroGltf(heroGltf, document);
    WarningCapture warnings("which is outside the project");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroGltf);
    ASSERT_FALSE(heroGuid.IsNull());
    (void)m_AssetManager.GetRegistry().GetDependencies(heroGuid);

    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a model that reads a file outside the project gives one warning";
    EXPECT_NE(messages[0].find("/Models/Hero/Hero.gltf' names '"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("Move '" + PathToUtf8(fs::weakly_canonical(m_Root.Path() / "outside" / "Leak.png")) +
                               "' into the project's Assets folder and name it from '"),
              std::string::npos)
        << messages[0];
}

TEST_F(ModelReferenceCollection, GltfBufferFileThatIsNotThereGivesOneWarningThatNamesTheModelAndTheFile)
{
    WriteTextFile(m_ProjectAssets / "Models" / "Hero" / "Hero.gltf", kHeroGltf);
    WarningCapture warnings("Hero.bin");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(m_ProjectAssets / "Models" / "Hero" / "Hero.gltf");
    ASSERT_FALSE(heroGuid.IsNull());
    (void)m_AssetManager.GetRegistry().GetDependencies(heroGuid);

    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a missing buffer file of a model gives one warning";
    EXPECT_NE(messages[0].find("Model '" + PathToUtf8(fs::weakly_canonical(m_ProjectAssets)) +
                               "/Models/Hero/Hero.gltf' names a buffer file that is not there"),
              std::string::npos)
        << messages[0];
    EXPECT_NE(messages[0].find("Put the file at '" + PathToUtf8(fs::weakly_canonical(m_ProjectAssets)) +
                               "/Models/Hero/Hero.bin'."),
              std::string::npos)
        << messages[0];
}

// An exported game holds a glTF's image and buffer in its packed file only: the scan finds them there and gives no
// warning that they are not there.
TEST_F(ModelReferenceCollection, GltfImageAndBufferThatOnlyThePackedFileHoldsGiveNoWarning)
{
    WriteHeroGltf(m_ProjectAssets / "Models" / "Hero" / "Hero.gltf", kHeroGltf);
    const FileSystem::ScopedShippedContent shipped(
        m_Root.Path() / "Content.gepak", fs::weakly_canonical(m_ProjectAssets),
        {{"Models/Hero/Hero.bin", std::vector<std::uint8_t>(36, 0)}, {"Models/Hero/Hero_albedo.png", {'p'}}});
    WarningCapture warnings("is not there");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(m_ProjectAssets / "Models" / "Hero" / "Hero.gltf");
    ASSERT_FALSE(heroGuid.IsNull());
    (void)m_AssetManager.GetRegistry().GetDependencies(heroGuid);

    const std::vector<std::string> messages = warnings.Messages();
    EXPECT_TRUE(messages.empty()) << messages.front();
}

TEST_F(ModelReferenceCollection, GlbExternalBufferShipsWithItsModelAndTheModelLoadsFromTheShippedFiles)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    WriteHeroGltf(heroDir / "Hero.glb", GlbOf(kHeroGltf));
    WriteTextFile(heroDir / "Hero_albedo.png", "PNGDATA");
    WriteEmptyScene(m_ProjectAssets);
    Mount();
    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Hero/Hero.glb");

    ASSERT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero.glb"), nullptr) << "the model did not ship";
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero.bin"), nullptr)
        << "the external buffer the .glb reads did not ship";

    CopyShipped(manifest, m_Root.Path() / "shipped");
    ModelAsset model(GUID::Generate(), m_Root.Path() / "shipped" / "Assets" / "Models" / "Hero" / "Hero.glb");
    EXPECT_TRUE(model.Load()) << "the model does not load from the shipped files";
}

TEST_F(ModelReferenceCollection, GltfBufferUriWithAPercentEscapeShipsTheFileItDecodesTo)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    std::string document = kHeroGltf;
    document.replace(document.find("Hero.bin"), std::string_view("Hero.bin").size(), "Hero%20body.bin");
    WriteTextFile(heroDir / "Hero.gltf", document);
    const float positions[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::ofstream(heroDir / "Hero body.bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(positions), sizeof(positions));
    WriteEmptyScene(m_ProjectAssets);
    Mount();
    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Hero/Hero.gltf");

    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero body.bin"), nullptr)
        << "the buffer file the escaped URI names did not ship";
    CopyShipped(manifest, m_Root.Path() / "shipped");
    ModelAsset model(GUID::Generate(), m_Root.Path() / "shipped" / "Assets" / "Models" / "Hero" / "Hero.gltf");
    EXPECT_TRUE(model.Load()) << "the model does not load from the shipped files";
}

// A folder named with U+82F1, which the Western European code page (1252) has no character for.
TEST_F(ModelReferenceCollection, ModelInAFolderNamedOutsideTheCodePageShipsTheFilesItReads)
{
    const std::string folder = "Models/\xE8\x8B\xB1";
    const fs::path folderPath = m_ProjectAssets / PathFromUtf8(folder);
    WriteHeroGltf(folderPath / "Gltf" / "Hero.gltf", kHeroGltf);
    WriteTextFile(folderPath / "Gltf" / "Hero_albedo.png", "PNGDATA");
    WriteTextFile(folderPath / "Fbx" / "hero.fbx", kHeroFbx);
    WriteTextFile(folderPath / "Fbx" / "Textures" / "hero_albedo.png", "TEXTURE");
    // This FBX names a .tga texture with U+82F1 in its name; only a .png of that stem is on disk.
    const std::string texture = "\xE8\x8B\xB1_albedo";
    std::string named = kHeroFbx;
    for (size_t at = named.find("hero_albedo.png"); at != std::string::npos; at = named.find("hero_albedo.png"))
        named.replace(at, std::string_view("hero_albedo.png").size(), texture + ".tga");
    WriteTextFile(folderPath / "FbxNamed" / "hero.fbx", named);
    WriteTextFile(folderPath / "FbxNamed" / "Textures" / PathFromUtf8(texture + ".png"), "TEXTURE");
    WriteEmptyScene(m_ProjectAssets);
    Mount();

    const AssetManifest gltf = CollectSceneNaming(m_AssetManager, m_ProjectAssets, folder + "/Gltf/Hero.gltf");
    EXPECT_NE(FindByOutputPath(gltf, "Assets/" + folder + "/Gltf/Hero.bin"), nullptr)
        << "the glTF's external buffer did not ship";
    EXPECT_NE(FindByOutputPath(gltf, "Assets/" + folder + "/Gltf/Hero_albedo.png"), nullptr)
        << "the glTF's image did not ship";

    const AssetManifest fbx = CollectSceneNaming(m_AssetManager, m_ProjectAssets, folder + "/Fbx/hero.fbx");
    EXPECT_NE(FindByOutputPath(fbx, "Assets/" + folder + "/Fbx/Textures/hero_albedo.png"), nullptr)
        << "the FBX's texture did not ship";

    const AssetManifest fbxNamed = CollectSceneNaming(m_AssetManager, m_ProjectAssets, folder + "/FbxNamed/hero.fbx");
    EXPECT_NE(FindByOutputPath(fbxNamed, "Assets/" + folder + "/FbxNamed/Textures/" + texture + ".png"), nullptr)
        << "the FBX's texture named outside the code page did not ship";
}

// The project's Assets folder is a symbolic link to the real folder: the files the model reads are inside the project.
TEST_F(ModelReferenceCollection, ModelInAnAssetSourceWhoseRootIsASymbolicLinkShipsTheFilesItReads)
{
    const fs::path realAssets = m_Root.Path() / "real" / "Assets";
    fs::create_directories(realAssets);
    fs::remove(m_ProjectAssets);
    std::error_code error;
    fs::create_directory_symlink(realAssets, m_ProjectAssets, error);
    if (error)
        GTEST_SKIP() << "this file system did not make the symbolic link: " << error.message();
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    WriteHeroGltf(heroDir / "Hero.gltf", kHeroGltf);
    WriteTextFile(heroDir / "Hero_albedo.png", "PNGDATA");
    WriteEmptyScene(m_ProjectAssets);
    WarningCapture warnings("which is outside the project");
    Mount();

    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Hero/Hero.gltf");
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero.bin"), nullptr)
        << "the external buffer the model reads did not ship";
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero_albedo.png"), nullptr)
        << "the image the model reads did not ship";
    // The load reads the buffer by its resolved path, which is under the link's target and not under the spelled root.
    ModelAsset model(GUID::Generate(), heroDir / "Hero.gltf");
    AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
    EXPECT_TRUE(model.Load()) << "the model under the linked root does not load";
    const std::vector<std::string> messages = warnings.Messages();
    EXPECT_TRUE(messages.empty()) << messages.front();
}

// A registry lookup by the resolved path of a file under a root spelled through a symbolic link finds its asset.
TEST_F(ModelReferenceCollection, RegistryLookupByTheResolvedPathOfAFileUnderALinkedRootFindsItsAsset)
{
    const fs::path realAssets = m_Root.Path() / "real" / "Assets";
    fs::create_directories(realAssets);
    fs::remove(m_ProjectAssets);
    std::error_code error;
    fs::create_directory_symlink(realAssets, m_ProjectAssets, error);
    if (error)
        GTEST_SKIP() << "this file system did not make the symbolic link: " << error.message();
    const fs::path spelled = m_ProjectAssets / "Models" / "Hero" / "Hero.gltf";
    WriteHeroGltf(spelled, kHeroGltf);
    Mount();

    const fs::path resolved = fs::canonical(spelled);
    ASSERT_NE(PathToUtf8(resolved), PathToUtf8(spelled.lexically_normal())) << "the lookup paths are the same";
    const AssetRegistry& registry = m_AssetManager.GetRegistry();
    const GUID guid = registry.GetAssetGUID(spelled);
    ASSERT_FALSE(guid.IsNull()) << "the model under the linked root is not registered";
    EXPECT_EQ(registry.GetAssetGUID(resolved), guid) << "a lookup by the resolved path does not find the model";
    EXPECT_TRUE(registry.IsAssetRegistered(resolved)) << "the resolved path is not registered";
}

// The root's link moves to another folder after the mount: a lookup by a path in the old folder ends and finds nothing.
TEST_F(ModelReferenceCollection, RegistryLookupInTheOldFolderOfAMovedRootLinkEndsWithNoAsset)
{
    const fs::path oldAssets = m_Root.Path() / "old" / "Assets";
    const fs::path newAssets = m_Root.Path() / "new" / "Assets";
    fs::create_directories(oldAssets);
    fs::create_directories(newAssets);
    fs::remove(m_ProjectAssets);
    std::error_code error;
    fs::create_directory_symlink(oldAssets, m_ProjectAssets, error);
    if (error)
        GTEST_SKIP() << "this file system did not make the symbolic link: " << error.message();
    const fs::path spelled = m_ProjectAssets / "Models" / "Hero" / "Hero.gltf";
    WriteHeroGltf(spelled, kHeroGltf);
    Mount();
    const fs::path oldResolved = fs::canonical(spelled);
    fs::remove(m_ProjectAssets);
    fs::create_directory_symlink(newAssets, m_ProjectAssets, error);
    ASSERT_FALSE(error) << error.message();

    EXPECT_TRUE(m_AssetManager.GetRegistry().GetAssetGUID(oldResolved).IsNull())
        << "a path outside every source root found an asset";
}

namespace
{

// The bytes of each image that `model` holds after a load run by `assets`, as text.
std::vector<std::string> ImagesLoadedBy(AssetManager& assets, ModelAsset& model)
{
    AssetManager::ScopedThreadAssetManager context(&assets);
    EXPECT_TRUE(model.Load());
    std::vector<std::string> images;
    for (const EmbeddedImage& image : model.GetEmbeddedImages())
        images.emplace_back(reinterpret_cast<const char*>(image.Data.Data()), image.Data.Size());
    return images;
}

bool Holds(const std::vector<std::string>& images, const std::string& bytes)
{
    return std::find(images.begin(), images.end(), bytes) != images.end();
}

} // namespace

TEST_F(ModelReferenceCollection, FbxTextureThatTheWalkFindsOutsideTheProjectIsNotReadAndGivesOneWarning)
{
    // The walk up from Models/Hero passes the Assets folder and finds Textures/ in the temporary root.
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, kHeroFbx);
    const fs::path outside = m_Root.Path() / "Textures" / "hero_albedo.png";
    WriteTextFile(outside, "OUTSIDE");
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, model), "OUTSIDE"))
        << "the load read a texture outside the project";
    // A second load and the registry's dependency scan of the same model repeat no warning.
    ModelAsset again(GUID::Generate(), heroFbx);
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, again), "OUTSIDE"));
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroFbx);
    ASSERT_FALSE(heroGuid.IsNull());
    m_AssetManager.GetRegistry().RefreshDependencies(heroGuid);
    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a texture outside the project gives one warning in a session";
    EXPECT_NE(messages[0].find("/Models/Hero/hero.fbx' names '"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("Move '" + PathToUtf8(fs::weakly_canonical(outside)) +
                               "' into the project's Assets folder and name it from '"),
              std::string::npos)
        << messages[0];
}

TEST_F(ModelReferenceCollection, FbxTextureInsideTheProjectIsReadAndShipsInPlaceOfTheExportedPathOutsideIt)
{
    // The exported absolute path names a file outside the project; a copy lies in the project's Textures folder.
    const fs::path outside = m_Root.Path() / "artist" / "hero_albedo.png";
    WriteTextFile(outside, "OUTSIDE");
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, HeroFbxNamingTexture(outside));
    WriteTextFile(m_ProjectAssets / "Models" / "Textures" / "hero_albedo.png", "INSIDE");
    WriteEmptyScene(m_ProjectAssets);
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    const std::vector<std::string> images = ImagesLoadedBy(m_AssetManager, model);
    EXPECT_TRUE(Holds(images, "INSIDE")) << "the load does not read the texture inside the project";
    EXPECT_FALSE(Holds(images, "OUTSIDE")) << "the load read the exported path outside the project";

    AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Hero/hero.fbx");
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Textures/hero_albedo.png"), nullptr)
        << "the texture the load reads did not ship";
    EXPECT_TRUE(warnings.Messages().empty()) << "a texture found inside the project gives no warning";
}

TEST_F(ModelReferenceCollection, FbxTextureInTheTexturesFolderAtTheRootOfTheAssetsIsReadAndShips)
{
    // The walk up from Models/Hero reaches the Assets folder, which is the source root, and finds Textures/ there.
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, kHeroFbx);
    WriteTextFile(m_ProjectAssets / "Textures" / "hero_albedo.png", "INSIDE");
    WriteEmptyScene(m_ProjectAssets);
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    EXPECT_TRUE(Holds(ImagesLoadedBy(m_AssetManager, model), "INSIDE"))
        << "the load does not read the texture in the Textures folder at the root of the assets";
    AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Hero/hero.fbx");
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Textures/hero_albedo.png"), nullptr) << "the texture did not ship";
    EXPECT_TRUE(warnings.Messages().empty()) << "a texture inside the project gives no warning";
}

TEST_F(ModelReferenceCollection, FbxModelAtTheRootOfTheAssetsReadsAndShipsTheTextureInTheTexturesFolder)
{
    // The walk starts at the source root itself.
    const fs::path heroFbx = m_ProjectAssets / "hero.fbx";
    WriteTextFile(heroFbx, kHeroFbx);
    WriteTextFile(m_ProjectAssets / "Textures" / "hero_albedo.png", "INSIDE");
    WriteEmptyScene(m_ProjectAssets);
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    EXPECT_TRUE(Holds(ImagesLoadedBy(m_AssetManager, model), "INSIDE"))
        << "the load does not read the texture in the Textures folder beside the model";
    AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "hero.fbx");
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Textures/hero_albedo.png"), nullptr) << "the texture did not ship";
    EXPECT_TRUE(warnings.Messages().empty()) << "a texture inside the project gives no warning";
}

TEST_F(ModelReferenceCollection, FbxTextureWalkDoesNotReadAFolderOutsideTheProjectBesideALinkIntoTheAssets)
{
    // Above the source root, project/Textures is a link into the assets and project/Materials beside it is outside.
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, kHeroFbx);
    WriteTextFile(m_ProjectAssets / "Shared" / "readme.txt", "SHARED");
    WriteTextFile(m_Root.Path() / "project" / "Materials" / "hero_albedo.png", "OUTSIDE");
    std::error_code error;
    fs::create_directory_symlink(m_ProjectAssets / "Shared", m_Root.Path() / "project" / "Textures", error);
    if (error)
        GTEST_SKIP() << "this file system did not make the symbolic link: " << error.message();
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, model), "OUTSIDE"))
        << "the walk read a texture in a folder outside the project beside a link into the assets";
    EXPECT_EQ(warnings.Messages().size(), 1u) << "the texture outside the project gives one warning";
}

TEST_F(ModelReferenceCollection, FbxTextureWalkDoesNotReadAFileThroughALinkOutOfTheProjectInALinkedTextureFolder)
{
    // Above the source root, project/Textures is a link into the assets, and Assets/Shared/Deep in it is a link out.
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, kHeroFbx);
    WriteTextFile(m_Root.Path() / "outside" / "Deep" / "hero_albedo.png", "OUTSIDE");
    fs::create_directories(m_ProjectAssets / "Shared");
    std::error_code error;
    fs::create_directory_symlink(m_ProjectAssets / "Shared", m_Root.Path() / "project" / "Textures", error);
    if (!error)
        fs::create_directory_symlink(m_Root.Path() / "outside" / "Deep", m_ProjectAssets / "Shared" / "Deep", error);
    if (error)
        GTEST_SKIP() << "this file system did not make the symbolic link: " << error.message();
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, model), "OUTSIDE"))
        << "the walk read a texture through a link out of the project inside a linked texture folder";
    EXPECT_EQ(warnings.Messages().size(), 1u) << "the texture outside the project gives one warning";
}

TEST_F(ModelReferenceCollection, FbxTextureNamedByAnExportedPathOutsideTheProjectOnItsDriveIsNotReadAndGivesOneWarning)
{
    // A file is at the exported path outside the project. The search on its drive finds it, and the warning names it.
    const fs::path outside = m_Root.Path() / "outside" / "hero_albedo.png";
    WriteTextFile(outside, "OUTSIDE");
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, HeroFbxNamingTexture(outside));
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, model), "OUTSIDE"))
        << "the load read a texture outside the project";
    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a texture outside the project on its drive gives one warning";
    EXPECT_NE(messages[0].find("Move '" + PathToUtf8(fs::weakly_canonical(outside)) + "'"), std::string::npos)
        << messages[0];
}

TEST_F(ModelReferenceCollection, FbxTextureNamedByAMissingExportedPathThatTheWalkFindsAboveTheProjectNamesTheFoundFile)
{
    // The exporter's path is not on this machine, and the walk finds the file above the project: the warning names the
    // file that the user must move.
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, HeroFbxNamingTexture(m_Root.Path() / "artist" / "hero_albedo.png"));
    const fs::path found = m_Root.Path() / "Textures" / "hero_albedo.png";
    WriteTextFile(found, "FOUND");
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, model), "FOUND"))
        << "the load read a texture outside the project";
    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a texture outside the project gives one warning";
    EXPECT_NE(messages[0].find("Move '" + PathToUtf8(fs::weakly_canonical(found)) + "'"), std::string::npos)
        << messages[0];
}

// The load warns once about a texture that is nowhere, with the model's path and the kind of the slot that stays
// empty. The dependency scan of the same model adds no second warning.
TEST_F(ModelReferenceCollection, FbxTextureThatIsNotThereGivesOneWarningFromTheLoadAndNoneFromTheDependencyScan)
{
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, kHeroFbx);
    WarningCapture warnings("hero_albedo.png");
    Mount();

    ModelAsset model(GUID::Generate(), heroFbx);
    EXPECT_TRUE(ImagesLoadedBy(m_AssetManager, model).empty());
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroFbx);
    ASSERT_FALSE(heroGuid.IsNull());
    {
        AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
        m_AssetManager.GetRegistry().RefreshDependencies(heroGuid);
    }
    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a missing texture gives one warning, from the load";
    EXPECT_NE(messages[0].find("the color texture 'hero_albedo.png' is not found"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("/Models/Hero/hero.fbx':"), std::string::npos) << messages[0];
}

namespace
{

// A model whose texture the FBX names by an absolute path outside the project, where no file is.
class FbxTextureNamedOutsideTheProject : public ModelReferenceCollection
{
  protected:
    // No file is anywhere. The load, a second load and the dependency scan give one warning, from the spelling of
    // `exported`: it names `spelled`.
    void ExpectOneWarningFromTheSpelling(const fs::path& exported, const std::string& spelled)
    {
        const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
        WriteTextFile(heroFbx, HeroFbxNamingTexture(exported));
        WarningCapture warnings("which is outside the project");
        Mount();

        ModelAsset model(GUID::Generate(), heroFbx);
        EXPECT_TRUE(ImagesLoadedBy(m_AssetManager, model).empty());
        ModelAsset again(GUID::Generate(), heroFbx);
        EXPECT_TRUE(ImagesLoadedBy(m_AssetManager, again).empty());
        const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroFbx);
        ASSERT_FALSE(heroGuid.IsNull());
        {
            // The scan reads the model with the project's bound, as in an editor whose engine holds this project.
            AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
            m_AssetManager.GetRegistry().RefreshDependencies(heroGuid);
        }
        const std::vector<std::string> messages = warnings.Messages();
        ASSERT_EQ(messages.size(), 1u) << "a texture named outside the project gives one warning in a session";
        EXPECT_NE(messages[0].find("/Models/Hero/hero.fbx'"), std::string::npos) << messages[0];
        EXPECT_NE(messages[0].find("Move '" + spelled + "' into the project's Assets folder"), std::string::npos)
            << messages[0];
    }
};

} // namespace

TEST_F(FbxTextureNamedOutsideTheProject, ByAnAbsolutePathWithNoFileThereGivesOneWarningThatNamesThePath)
{
    const fs::path exported = m_Root.Path() / "artist" / "hero_albedo.png";
    ExpectOneWarningFromTheSpelling(exported, PathToUtf8(fs::weakly_canonical(exported)));
}

TEST_F(FbxTextureNamedOutsideTheProject, ByAnAbsolutePathWithNoFileThereGivesOneWarningFromADependencyScanAlone)
{
    // The editor's startup scan or an export: the scan alone, with no load first, gives the warning.
    const fs::path exported = m_Root.Path() / "artist" / "hero_albedo.png";
    const fs::path heroFbx = m_ProjectAssets / "Models" / "Hero" / "hero.fbx";
    WriteTextFile(heroFbx, HeroFbxNamingTexture(exported));
    WarningCapture warnings("which is outside the project");
    Mount();

    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroFbx);
    ASSERT_FALSE(heroGuid.IsNull());
    {
        AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
        m_AssetManager.GetRegistry().RefreshDependencies(heroGuid);
    }
    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a scan alone of a model that names a missing file outside the project warns";
    EXPECT_NE(messages[0].find("Move '" + PathToUtf8(fs::weakly_canonical(exported)) + "'"), std::string::npos)
        << messages[0];
}

#if defined(_WIN32)
TEST_F(FbxTextureNamedOutsideTheProject, ByAPathOnADriveWithNoAssetSourceGivesOneWarningThatNamesThePath)
{
    // Only Windows spells a path on another drive. The warning names the path as the model spells it.
    const fs::path projectDrive = fs::absolute(m_ProjectAssets).root_name();
    const std::wstring drive = projectDrive == L"Z:" || projectDrive == L"z:" ? L"Y:" : L"Z:";
    const fs::path exported(drive + L"\\Art\\hero_albedo.png");
    ExpectOneWarningFromTheSpelling(exported, PathToUtf8(exported));
}
#endif

TEST_F(ModelReferenceCollection, GltfImageThatClimbsOutOfTheProjectIsNotReadAndGivesOneWarning)
{
    const fs::path outside = m_Root.Path() / "outside" / "Leak.png";
    WriteTextFile(outside, "LEAK");
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    std::string document = kHeroGltf;
    document.replace(document.find(images), images.size(),
                     R"([{"uri": "../../../../outside/Leak.png"}, {"uri": "../../../../outside/Leak.png"}])");
    const fs::path heroGltf = m_ProjectAssets / "Models" / "Hero" / "Hero.gltf";
    WriteHeroGltf(heroGltf, document);
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroGltf);
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, model), "LEAK"))
        << "the load read an image that climbs out of the project";
    AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
    const std::vector<uint8> bytes(document.begin(), document.end());
    for (const AssetLoadFile& file : HeroLoadStepFiles(m_AssetManager, bytes, heroGltf))
        EXPECT_NE(file.Path.filename(), outside.filename()) << "the decode reads an image outside the project";
    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "two images that name one file outside the project give one warning";
    EXPECT_NE(messages[0].find("/Models/Hero/Hero.gltf' names '"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("Move '" + PathToUtf8(fs::weakly_canonical(outside)) +
                               "' into the project's Assets folder and name it from '"),
              std::string::npos)
        << messages[0];
}

// The warning is given once per model and file: a second model that reads the same file gives its own warning.
TEST_F(ModelReferenceCollection, TwoModelsThatReadOneFileOutsideTheProjectGiveOneWarningEach)
{
    WriteTextFile(m_Root.Path() / "outside" / "Leak.png", "LEAK");
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    std::string document = kHeroGltf;
    document.replace(document.find(images), images.size(), R"([{"uri": "../../../../outside/Leak.png"}])");
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    WriteHeroGltf(heroDir / "Hero.gltf", document);
    WriteHeroGltf(heroDir / "Hero2.gltf", document);
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset hero(GUID::Generate(), heroDir / "Hero.gltf");
    ModelAsset hero2(GUID::Generate(), heroDir / "Hero2.gltf");
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, hero), "LEAK"));
    EXPECT_FALSE(Holds(ImagesLoadedBy(m_AssetManager, hero2), "LEAK"));
    EXPECT_EQ(warnings.Messages().size(), 2u) << "each model that reads the file outside gives its own warning";
}

TEST_F(ModelReferenceCollection, GltfImageThatClimbsButStaysInsideTheProjectIsRead)
{
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    std::string document = kHeroGltf;
    document.replace(document.find(images), images.size(), R"([{"uri": "../Textures/Hero_albedo.png"}])");
    const fs::path heroGltf = m_ProjectAssets / "Models" / "Hero" / "Hero.gltf";
    WriteHeroGltf(heroGltf, document);
    WriteTextFile(m_ProjectAssets / "Models" / "Textures" / "Hero_albedo.png", "INSIDE");
    WarningCapture warnings("which is outside the project");
    Mount();

    ModelAsset model(GUID::Generate(), heroGltf);
    EXPECT_TRUE(Holds(ImagesLoadedBy(m_AssetManager, model), "INSIDE"))
        << "the load does not read an image that climbs but stays inside the project";
    EXPECT_TRUE(warnings.Messages().empty()) << "an image inside the project gives no warning";
}

TEST_F(ModelReferenceCollection, GltfBufferThatClimbsOutOfTheProjectIsNotReadAndGivesOneWarning)
{
    const std::string buffers = R"([{"byteLength": 36, "uri": "Hero.bin"}])";
    std::string document = kHeroGltf;
    document.replace(document.find(buffers), buffers.size(),
                     R"([{"byteLength": 36, "uri": "../../../../outside/Hero.bin"}])");
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    document.replace(document.find(images), images.size(), R"([{"uri": "../../../../outside/Leak.png"}])");
    const fs::path heroGltf = m_ProjectAssets / "Models" / "Hero" / "Hero.gltf";
    WriteHeroGltf(heroGltf, document);
    WriteTextFile(m_Root.Path() / "outside" / "Leak.png", "LEAK");
    const fs::path outside = m_Root.Path() / "outside" / "Hero.bin";
    fs::rename(heroGltf.parent_path() / "Hero.bin", outside);
    WarningCapture warnings("which is outside the project");
    Mount();

    AssetManager::ScopedThreadAssetManager context(&m_AssetManager);
    const std::vector<uint8> bytes(document.begin(), document.end());
    for (const AssetLoadFile& file : HeroLoadStepFiles(m_AssetManager, bytes, heroGltf))
        EXPECT_EQ(file.Path.lexically_normal().parent_path(), heroGltf.parent_path())
            << "the decode reads a file outside the project: " << PathToUtf8(file.Path);
    ModelAsset model(GUID::Generate(), heroGltf);
    EXPECT_FALSE(model.Load()) << "the load read a buffer outside the project";
    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a buffer outside the project gives one warning";
    EXPECT_NE(messages[0].find("Move '" + PathToUtf8(fs::weakly_canonical(outside)) +
                               "' into the project's Assets folder and name it from '"),
              std::string::npos)
        << messages[0];
}

// The project's Assets folder is a symbolic link, and the FBX names its texture by the real path: the texture ships.
TEST_F(ModelReferenceCollection, FbxTextureNamedByItsRealPathUnderALinkedRootShipsAndGivesNoWarning)
{
    const fs::path realAssets = m_Root.Path() / "real" / "Assets";
    fs::create_directories(realAssets);
    fs::remove(m_ProjectAssets);
    std::error_code error;
    fs::create_directory_symlink(realAssets, m_ProjectAssets, error);
    if (error)
        GTEST_SKIP() << "this file system did not make the symbolic link: " << error.message();
    const fs::path texture = m_ProjectAssets / "Models" / "Textures" / "hero_albedo.png";
    WriteTextFile(texture, "TEXTURE");
    const fs::path realTexture = fs::canonical(texture);
    ASSERT_NE(PathToUtf8(realTexture), PathToUtf8(texture.lexically_normal())) << "the texture paths are the same";
    std::string document = kHeroFbx;
    const std::string fileName = "FileName: \"hero_albedo.png\"";
    document.replace(document.find(fileName), fileName.size(), "FileName: \"" + PathToUtf8(realTexture) + "\"");
    WriteTextFile(m_ProjectAssets / "Models" / "Hero" / "hero.fbx", document);
    WriteEmptyScene(m_ProjectAssets);
    WarningCapture warnings("which is outside the project");
    Mount();

    const AssetManifest manifest = CollectSceneNaming(m_AssetManager, m_ProjectAssets, "Models/Hero/hero.fbx");
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Textures/hero_albedo.png"), nullptr)
        << "the texture the model names by its real path did not ship";
    const std::vector<std::string> messages = warnings.Messages();
    EXPECT_TRUE(messages.empty()) << messages.front();
}

// The export ships the image files the load reads for URIs with escapes: the files the decoded URIs name.
TEST_F(ModelReferenceCollection, GltfImageUrisWithEscapesShipTheFilesTheLoadReads)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    std::string gltf = kHeroGltf;
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    gltf.replace(gltf.find(images), images.size(), R"([{"uri": "My%20Rock.png"}, {"uri": "Gr\u00fcn.png"}])");
    WriteTextFile(heroDir / "Hero.gltf", gltf);
    const float positions[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::ofstream(heroDir / "Hero.bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(positions), sizeof(positions));
    for (const char* image : {"My Rock.png", "Gr\xC3\xBCn.png"})
        WriteTextFile(heroDir / PathFromUtf8(image), "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene", "[scene name=\"Field\" version=1]\n");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroDir / "Hero.gltf");
    ASSERT_FALSE(heroGuid.IsNull());
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "[resource id=\"hero\" path=\"Models/Hero/Hero.gltf\" guid=\"" + heroGuid.ToString() + "\"]\n");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});
    for (const char* image : {"My Rock.png", "Gr\xC3\xBCn.png"})
        EXPECT_NE(FindByOutputPath(manifest, std::string("Assets/Models/Hero/") + image), nullptr)
            << image << " did not ship";
    EXPECT_TRUE(manifest.unresolvedDependencies.empty());
}

// The scene that places the model at `model`, its path relative to the assets.
void WriteFieldSceneOf(const fs::path& assets, const GUID& model, const std::string& path)
{
    WriteTextFile(assets / "Scenes" / "Field.scene",
                  "[scene name=\"Field\" version=1]\n"
                  "[resource id=\"hero\" path=\"" + path + "\" guid=\"" + model.ToString() + "\"]\n");
}

// The 36 bytes of Hero.bin: the triangle's positions.
void WriteHeroBin(const fs::path& file)
{
    const float positions[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(positions), sizeof(positions));
}

// Names that are not UTF-8 (a code page 1252 byte, a lone surrogate) do not hide the files the model reads: the export
// ships its image and its buffer.
TEST_F(ModelReferenceCollection, GltfWithNamesThatAreNotUtf8ShipsItsImageAndItsBuffer)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    std::string gltf = kHeroGltf;
    const std::string nodes = R"("nodes": [{"mesh": 0}])";
    gltf.replace(gltf.find(nodes), nodes.size(), "\"nodes\": [{\"mesh\": 0, \"name\": \"Caf\xE9\"}, {\"name\": \"Half \\ud83d\"}]");
    WriteTextFile(heroDir / "Hero.gltf", gltf);
    WriteHeroBin(heroDir / "Hero.bin");
    WriteTextFile(heroDir / "Hero_albedo.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene", "[scene name=\"Field\" version=1]\n");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroDir / "Hero.gltf");
    ASSERT_FALSE(heroGuid.IsNull());
    WriteFieldSceneOf(m_ProjectAssets, heroGuid, "Models/Hero/Hero.gltf");

    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});
    for (const char* file : {"Hero_albedo.png", "Hero.bin"})
        EXPECT_NE(FindByOutputPath(manifest, std::string("Assets/Models/Hero/") + file), nullptr)
            << file << " did not ship";
}

// An image path that is not UTF-8 names no file: the load's step reads none for it, the dependency scan gives no edge
// and warns, and the model's other image still ships.
TEST_F(ModelReferenceCollection, GltfImageNamedByAPathThatIsNotUtf8IsNotReadAndGivesAWarning)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    std::string gltf = kHeroGltf;
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    gltf.replace(gltf.find(images), images.size(), "[{\"uri\": \"Hero_albedo.png\"}, {\"uri\": \"Caf\xE9.png\"}]");
    WriteTextFile(heroDir / "Hero.gltf", gltf);
    WriteHeroBin(heroDir / "Hero.bin");
    WriteTextFile(heroDir / "Hero_albedo.png", "PNGDATA");
    WriteTextFile(m_ProjectAssets / "Scenes" / "Field.scene", "[scene name=\"Field\" version=1]\n");
    WarningCapture warnings("not UTF-8");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroDir / "Hero.gltf");
    ASSERT_FALSE(heroGuid.IsNull());
    (void)m_AssetManager.GetRegistry().GetDependencies(heroGuid);
    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_FALSE(messages.empty()) << "the scan does not warn";
    EXPECT_NE(messages[0].find("Hero.gltf"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("the engine reads no file by that name"), std::string::npos) << messages[0];

    // The step names Hero.bin, so it read the document; a lone surrogate and a percent escape name no file either.
    std::string stepGltf = gltf;
    stepGltf.replace(stepGltf.find("\"Caf"), 0, "\"Caf\\ude00.png\"}, {\"uri\": \"Caf%E9.png\"}, {\"uri\": ");
    const std::vector<uint8> bytes(stepGltf.begin(), stepGltf.end());
    bool namesTheBuffer = false;
    for (const AssetLoadFile& file : HeroLoadStepFiles(m_AssetManager, bytes, heroDir / "Hero.gltf"))
    {
        namesTheBuffer = namesTheBuffer || file.Path.filename() == "Hero.bin";
        EXPECT_EQ(PathToUtf8(file.Path).find("Caf"), std::string::npos) << "the step reads " << PathToUtf8(file.Path);
    }
    EXPECT_TRUE(namesTheBuffer) << "the step names no file: the decode reads the disk";

    WriteFieldSceneOf(m_ProjectAssets, heroGuid, "Models/Hero/Hero.gltf");
    AssetCollector collector(m_AssetManager);
    const AssetManifest manifest = collector.CollectFromScenes({"Scenes/Field.scene"});
    EXPECT_NE(FindByOutputPath(manifest, "Assets/Models/Hero/Hero_albedo.png"), nullptr) << "the good image did not ship";
    EXPECT_TRUE(manifest.unresolvedDependencies.empty()) << "the scan gives an edge to a file the path does not name";
}

// A buffer path that is not UTF-8 names no file: the load's step does not read one for it, and still names the model's
// other buffer.
TEST_F(ModelReferenceCollection, GltfBufferNamedByAPathThatIsNotUtf8IsNotReadByTheLoadStep)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    fs::create_directories(heroDir);
    WriteHeroBin(heroDir / "Hero.bin");
    Mount();
    std::string gltf = kHeroGltf;
    const std::string buffers = R"([{"byteLength": 36, "uri": "Hero.bin"}])";
    gltf.replace(gltf.find(buffers), buffers.size(),
                 "[{\"byteLength\": 36, \"uri\": \"Hero.bin\"}, {\"byteLength\": 36, \"uri\": \"Caf\xE9.bin\"}, "
                 "{\"byteLength\": 36, \"uri\": \"Caf\\ude00.bin\"}, {\"byteLength\": 36, \"uri\": \"Caf%E9.bin\"}]");
    const std::vector<uint8> bytes(gltf.begin(), gltf.end());
    bool namesTheBuffer = false;
    for (const AssetLoadFile& file : HeroLoadStepFiles(m_AssetManager, bytes, heroDir / "Hero.gltf"))
    {
        namesTheBuffer = namesTheBuffer || file.Path.filename() == "Hero.bin";
        EXPECT_EQ(PathToUtf8(file.Path).find("Caf"), std::string::npos) << "the step reads " << PathToUtf8(file.Path);
    }
    EXPECT_TRUE(namesTheBuffer) << "the step names no file: the decode reads the disk";
}

// The warning for an image that is not there gives the image's path as text, its JSON escapes undone.
TEST_F(ModelReferenceCollection, GltfImageThatIsNotThereIsNamedInTheWarningByItsDecodedText)
{
    const fs::path heroDir = m_ProjectAssets / "Models" / "Hero";
    std::string gltf = kHeroGltf;
    const std::string images = R"([{"uri": "Hero_albedo.png"}])";
    gltf.replace(gltf.find(images), images.size(), R"([{"uri": "H\u00e9ro.png"}])");
    WriteHeroGltf(heroDir / "Hero.gltf", gltf);
    WarningCapture warnings("which is not there");
    Mount();
    const GUID heroGuid = m_AssetManager.GetRegistry().GetAssetGUID(heroDir / "Hero.gltf");
    ASSERT_FALSE(heroGuid.IsNull());
    (void)m_AssetManager.GetRegistry().GetDependencies(heroGuid);

    const std::vector<std::string> messages = warnings.Messages();
    ASSERT_EQ(messages.size(), 1u) << "a missing image of a model gives one warning";
    EXPECT_NE(messages[0].find("names the image 'H\xC3\xA9ro.png'"), std::string::npos) << messages[0];
}
