// A reference whose GUID names no asset uses the file at its path. The list of the AssetManager says so: one entry for
// each scene, prefab, material or clip and GUID. A reference that is right makes no entry.

#include <gtest/gtest.h>

#include "TemporaryWorkspaceEngineFixture.h"

#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ReferencesFoundByPath.h"
#include "ECS/World.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/TextureService.h"
#include "Memory/AllocationCountScope.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneEngineEmbedMaterializer.h"
#include "Scene/SceneIO.h"

#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace
{
constexpr std::string_view kWood = "Materials/Wood.material";

class ReferencesFoundByPathTest : public Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    void SetUp() override
    {
        TemporaryWorkspaceEngineFixture::SetUp();
        if (HasFatalFailure())
            return;
        m_Resolver.emplace(Assets(), EngineCore::GetInstance().GetResolvedAssetRoot(),
                           Scene::AssetManagerSceneResolver::UnknownFile::Register);
        m_Wood = WriteAsset(kWood, "{}");
        TakeEntries();
    }

    void TearDown() override
    {
        m_Resolver.reset();
        TemporaryWorkspaceEngineFixture::TearDown();
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    static std::filesystem::path PathOf(std::string_view file)
    {
        return (EngineCore::GetInstance().GetResolvedAssetRoot() / file).lexically_normal();
    }

    static GUID WriteAsset(std::string_view file, std::string_view text)
    {
        const std::filesystem::path path = PathOf(file);
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        const auto registered = Assets().GetRegistry().RegisterAssetByPath(path);
        EXPECT_TRUE(registered.IsOk()) << file;
        return registered.IsOk() ? registered.Value() : GUID::Null();
    }

    // An entity whose renderer names the material `path` by `guid`; no guid for a null one.
    static std::string EntityWithMaterial(std::string_view id, std::string_view path, const GUID& guid)
    {
        const std::string saved = guid.IsNull() ? std::string() : " guid=\"" + guid.ToString() + "\"";
        return std::format("[entity id=\"{}\"]\nMeshRenderer.material = [path=\"{}\"{}]\n", id, path, saved);
    }

    void ReadScene(ECS::World& world, std::string_view file)
    {
        const Scene::SceneReadOptions options{.AssetResolver = &*m_Resolver,
                                              .AssetRootOverride = m_Resolver->GetAssetRoot()};
        const auto read = Scene::ReadSceneInto(world, PathOf(file), options);
        ASSERT_TRUE(read) << read.Error->message;
    }

    void WriteScene(ECS::World& world, std::string_view file, const std::string& backupOf = {})
    {
        Scene::SceneWriteOptions options;
        options.assetResolver = &*m_Resolver;
        options.assetRootOverride = m_Resolver->GetAssetRoot();
        options.backupOf = backupOf;
        const auto written = Scene::WriteSceneFile(world, PathOf(file), options);
        ASSERT_TRUE(written) << written.Error->message;
    }

    static ReferencesFoundByPath& List() { return Assets().GetReferencesFoundByPath(); }

    // The entries, after the note that they changed is taken.
    static std::vector<ReferenceFoundByPath> TakeEntries()
    {
        List().TakeChange();
        return List().GetAll();
    }

    std::optional<Scene::AssetManagerSceneResolver> m_Resolver;
    GUID m_Wood;
    const GUID m_Unknown = GUID("0f3f3a52-1111-4222-8333-944455556666");
};

// Many objects of a scene use one material whose GUID the project does not know. They are one entry with the number.
// The scene is read again and gives the same number. A save writes the GUID of the file, and the entry goes.
TEST_F(ReferencesFoundByPathTest, ASceneHasOneEntryForEachGuidUntilItIsSaved)
{
    constexpr uint32 kObjects = 500;
    std::string text = "[scene name=\"Yard\" version=1]\n";
    for (uint32 object = 0; object < kObjects; ++object)
        text += EntityWithMaterial(std::format("wall{}", object), kWood, m_Unknown);
    const GUID yard = WriteAsset("Yard.scene", text);
    ECS::World world;
    for (const char* read : {"first read", "second read"})
    {
        SCOPED_TRACE(read);
        ASSERT_NO_FATAL_FAILURE(ReadScene(world, "Yard.scene"));
        const std::vector<ReferenceFoundByPath> entries = TakeEntries();
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_EQ(entries[0].User, yard);
        EXPECT_EQ(entries[0].UserFile, PathOf("Yard.scene"));
        EXPECT_EQ(entries[0].Guid, m_Unknown);
        EXPECT_EQ(entries[0].Path, kWood);
        EXPECT_EQ(entries[0].Found, m_Wood);
        EXPECT_EQ(entries[0].Places, kObjects);
    }

    ASSERT_NO_FATAL_FAILURE(WriteScene(world, "Yard.autosave.scene", "Yard.scene"));
    EXPECT_EQ(TakeEntries().size(), 1u) << "a backup leaves the file of the scene as it was";
    ASSERT_NO_FATAL_FAILURE(WriteScene(world, "Yard.scene"));
    EXPECT_TRUE(List().TakeChange());
    EXPECT_TRUE(TakeEntries().empty());
    ASSERT_NO_FATAL_FAILURE(ReadScene(world, "Yard.scene"));
    EXPECT_TRUE(TakeEntries().empty()) << "the saved scene still names the unknown GUID";
}

// The scan at the start of a project can reach a scene after the editor opened it.
TEST_F(ReferencesFoundByPathTest, ASceneThatIsRegisteredAfterItsReadIsSettledByItsSave)
{
    const std::filesystem::path yard = PathOf("Yard.scene");
    std::ofstream(yard, std::ios::binary) << "[scene name=\"Yard\" version=1]\n"
                                          << EntityWithMaterial("wall", kWood, m_Unknown);
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(ReadScene(world, "Yard.scene"));
    ASSERT_EQ(TakeEntries().size(), 1u);
    ASSERT_TRUE(Assets().GetRegistry().RegisterAssetByPath(yard).IsOk());
    ASSERT_NO_FATAL_FAILURE(WriteScene(world, "Yard.scene"));
    EXPECT_TRUE(TakeEntries().empty());
}

// References that are right, and those that no path can help. A built-in shape, an asset that is missing and a file
// that the project does not list yet are never found by their path only.
TEST_F(ReferencesFoundByPathTest, AReferenceThatNamesItsAssetMakesNoEntry)
{
    const std::filesystem::path unlisted = PathOf("Materials/New.material");
    std::ofstream(unlisted, std::ios::binary) << "{}";
    const GUID guidOfUnlisted = Assets().GetRegistry().GetOrCreateAssetGUID(unlisted);
    const std::string cube = Engine::Renderer::PrimitiveGenerator::CubeGuid().ToString();
    WriteAsset("Yard.scene", "[scene name=\"Yard\" version=1]\n" + EntityWithMaterial("byPath", kWood, GUID::Null()) +
                                 EntityWithMaterial("byBoth", kWood, m_Wood) +
                                 EntityWithMaterial("moved", "Materials/OldName.material", m_Wood) +
                                 EntityWithMaterial("unlisted", "Materials/New.material", guidOfUnlisted) +
                                 EntityWithMaterial("missing", "Materials/Gone.material", GUID::Generate()) +
                                 "[entity id=\"shape\"]\nMeshRenderer.mesh = \"" + cube + "\"\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(ReadScene(world, "Yard.scene"));

    EXPECT_FALSE(List().TakeChange());
    EXPECT_TRUE(TakeEntries().empty());
}

// The prefab file has the reference, so it is the user, and a save of the scene does not settle it.
TEST_F(ReferencesFoundByPathTest, TheReferenceOfAPrefabIsTheOneOfItsFile)
{
    const GUID crate =
        WriteAsset("Crate.prefab", "[prefab version=1]\n" + EntityWithMaterial("root", kWood, m_Unknown));
    WriteAsset("Yard.scene", "[scene name=\"Yard\" version=1]\n[resource id=\"p\" path=\"Crate.prefab\"]\n"
                             "[prefab id=\"one\" source=\"p\"]\n[prefab id=\"two\" source=\"p\"]\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(ReadScene(world, "Yard.scene"));
    // A save reads the prefab again to compare it with its instances.
    ASSERT_NO_FATAL_FAILURE(WriteScene(world, "Yard.scene"));

    const std::vector<ReferenceFoundByPath> entries = TakeEntries();
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].User, crate);
    AssetMetadata prefab;
    ASSERT_TRUE(Assets().GetRegistry().TryGetAssetMetadata(crate, prefab));
    EXPECT_EQ(entries[0].UserFile, prefab.Path.OnDisk());
    EXPECT_EQ(entries[0].Places, 0u);
}

// The backup of a scene is read in place of the scene, and no save writes the backup. So its references count for the
// open scene, under no file, and go with the scene. A subscene has its own file also there.
TEST_F(ReferencesFoundByPathTest, TheReferencesOfABackupAreThoseOfTheOpenScene)
{
    const GUID shed =
        WriteAsset("Shed.scene", "[scene name=\"Shed\" version=1]\n" + EntityWithMaterial("roof", kWood, m_Unknown));
    WriteAsset("Kept.scene", "[scene name=\"Yard\" version=1]\n[resource id=\"s\" path=\"Shed.scene\"]\n" +
                                 EntityWithMaterial("wall", kWood, m_Unknown) +
                                 "[subscene id=\"shed\" source=\"s\"]\n");
    WriteAsset("Garden.scene", "[scene name=\"Garden\" version=1]\n" + EntityWithMaterial("bed", kWood, m_Wood));
    ECS::World world;
    const Scene::SceneReadOptions options{.AssetResolver = &*m_Resolver,
                                          .AssetRootOverride = m_Resolver->GetAssetRoot(),
                                          .CopyOf = PathOf("Yard.scene")};
    const auto read = Scene::ReadSceneInto(world, PathOf("Kept.scene"), options);
    ASSERT_TRUE(read) << read.Error->message;
    std::vector<ReferenceFoundByPath> entries = TakeEntries();
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_TRUE(entries[0].User.IsNull());
    EXPECT_TRUE(entries[0].UserFile.empty());
    EXPECT_EQ(entries[1].User, shed);

    ASSERT_NO_FATAL_FAILURE(ReadScene(world, "Garden.scene"));
    entries = TakeEntries();
    ASSERT_EQ(entries.size(), 1u) << "the reference of the backup is under the next scene";
    EXPECT_EQ(entries[0].User, shed);
}

// A save copies the lines of a material that is written inside a scene file, so nobody can settle its texture in the
// editor.
TEST_F(ReferencesFoundByPathTest, TheTextureOfAnEmbeddedMaterialMakesNoEntry)
{
    WriteAsset("Textures/Bark.png", "no picture");
    WriteAsset("Yard.scene", std::format("[scene name=\"Yard\" version=1]\n[embed id=\"paint\" type=\"Material\"]\n"
                                         "texture.albedoMap = [path=\"Textures/Bark.png\" guid=\"{}\"]\n"
                                         "[entity id=\"wall\"]\nMeshRenderer.material = #paint\n",
                                         m_Unknown.ToString()));
    ECS::World world;
    Scene::SceneEngineEmbedMaterializer materializer(Assets());
    const Scene::SceneReadOptions options{.AssetResolver = &*m_Resolver,
                                          .AssetRootOverride = m_Resolver->GetAssetRoot()};
    const auto read =
        Scene::ReadSceneInto(world, PathOf("Yard.scene"), options, {.EmbedMaterializer = &materializer});
    ASSERT_TRUE(read) << read.Error->message;
    EXPECT_FALSE(read.Degradation.IsDegraded()) << "the material did not load, so its texture was not looked up";
    EXPECT_TRUE(TakeEntries().empty());
}

// The renderer looks a texture up again for each material that it registers and for each edit, also on a worker.
TEST_F(ReferencesFoundByPathTest, ATextureIsAnEntryOfItsMaterialOnce)
{
    const GUID bark = WriteAsset("Textures/Bark.png", "no picture");
    const Engine::Renderer::TextureService textures;
    const std::string path = "Textures/Bark.png";
    EXPECT_EQ(textures.ResolveTextureRefGuid(GUID::Null(), m_Unknown.ToString(), path), bark);
    EXPECT_EQ(textures.ResolveTextureRefGuid(m_Wood, bark.ToString(), path), bark);
    EXPECT_FALSE(List().TakeChange()) << "a lookup without a user, or of the right texture, made an entry";

    EXPECT_EQ(textures.ResolveTextureRefGuid(m_Wood, m_Unknown.ToString(), path), bark);
    EXPECT_TRUE(List().TakeChange());
    EXPECT_EQ(textures.ResolveTextureRefGuid(m_Wood, m_Unknown.ToString(), path), bark);
    EXPECT_FALSE(List().TakeChange());
    const std::vector<ReferenceFoundByPath> entries = TakeEntries();
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].User, m_Wood);
    EXPECT_EQ(entries[0].Guid, m_Unknown);
    EXPECT_EQ(entries[0].Found, bark);

    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    const bool isKnown = List().Contains(m_Wood, m_Unknown);
    EXPECT_EQ(allocations.Count(), 0u);
    EXPECT_TRUE(isKnown);
}

// A clip names the model that it was made for. A GUID that names an asset of another type is known, so the clip did not
// lose its model.
TEST_F(ReferencesFoundByPathTest, TheModelOfAClipIsAnEntryOfTheClip)
{
    const GUID knight = WriteAsset("Characters/Knight.fbx", "model");
    AnimationClip clip(GUID::Generate(), PathOf("Walk.anim"));
    const auto modelOf = [this, &clip](const GUID& guid)
    {
        clip.SetSource(AssetReference(guid, AssetType::Model, "Characters/Knight.fbx"), 0);
        return ResolveClipSourceModel(*m_Resolver, clip).guid;
    };
    EXPECT_EQ(modelOf(GUID::Null()), knight);
    EXPECT_EQ(modelOf(knight), knight);
    EXPECT_EQ(modelOf(m_Wood), knight);
    EXPECT_TRUE(TakeEntries().empty());

    EXPECT_EQ(modelOf(m_Unknown), knight);
    const std::vector<ReferenceFoundByPath> entries = TakeEntries();
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].User, clip.GetGUID());
    EXPECT_EQ(entries[0].UserFile, clip.GetPath().OnDisk());
    EXPECT_EQ(entries[0].Found, knight);
}

// A pull or another program repairs the material. Its entry goes with the report of the file, before a listener reads
// the material again.
TEST_F(ReferencesFoundByPathTest, AChangedFileLosesItsEntries)
{
    Assets().SetHotReloadEnabled(true); // as the editor runs
    WriteAsset("Textures/Bark.png", "no picture");
    const Engine::Renderer::TextureService textures;
    (void)textures.ResolveTextureRefGuid(m_Wood, m_Unknown.ToString(), "Textures/Bark.png");
    ASSERT_EQ(TakeEntries().size(), 1u);
    bool wasReported = false;
    const auto files = Assets().FilesChanged.Subscribe(
        [&wasReported](std::span<const GUID>)
        {
            wasReported = true;
            EXPECT_TRUE(List().IsEmpty()) << "a listener that reads the file cannot add its entry";
        });
    int changes = 0;
    const auto list = Assets().ReferencesFoundByPathChanged.Subscribe([&changes] { ++changes; });
    Assets().Update();
    EXPECT_EQ(changes, 0) << "no entry changed since the test took them";

    auto write = Assets().ExpectWrite(PathOf(kWood));
    std::ofstream(PathOf(kWood), std::ios::binary) << "{ }";
    write.Report(PathOf(kWood));
    Assets().Update();
    Assets().Update();

    EXPECT_TRUE(wasReported);
    EXPECT_EQ(changes, 1);
}
} // namespace
} // namespace GameEngine
