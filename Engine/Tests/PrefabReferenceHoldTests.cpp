// The hold of the prefabs that PrefabRef fields name: the files each hold reads, the [include]
// sections of a held prefab file, and the prefabs that a held prefab names itself. And the hold of a
// prefab whose file moves.

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/AssetRef.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Reflection.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileOpenRecorder.h"
#include "FileSystem/RenameWithRetry.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/PrefabSpawn.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "SceneProbeRegistration.h"
#include "Scripting/ScriptsConfig.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// A component with a PrefabRef field, as a game's spawner would author one.
struct HeldPrefabProbe
{
    GameEngine::Components::PrefabRef Prefab;
};
GE_REFLECT(HeldPrefabProbe, Prefab);

namespace GameEngine
{
namespace
{

void EnsureProbeRegistered()
{
    static const bool registered = []
    {
        RegisterProbe<HeldPrefabProbe>("HeldPrefabProbe");
        // The handler that a scene load reads the probe through, registered by a first add.
        ECS::World registration;
        registration.AddComponentImmediate(registration.CreateEntity(), HeldPrefabProbe{});
        return true;
    }();
    ASSERT_TRUE(registered);
}

void WriteText(const std::filesystem::path& path, std::string_view text)
{
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

// A prefab whose root carries the name `rootName`.
std::string NamedPrefab(std::string_view rootName)
{
    return "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"" + std::string(rootName) + "\"\n";
}

// A scene file to include: it declares the resource "nested", the prefab file `nested`.
std::string PartsNaming(std::string_view nested)
{
    return "[scene name=\"Parts\" version=1]\n[resource id=\"nested\" path=\"" + std::string(nested) + "\"]\n";
}

// The names of the entities of the template of `prefab` that `library` holds.
std::vector<std::string> TemplateNamesIn(Scene::PrefabLibrary& library, const GUID& prefab)
{
    std::vector<std::string> names;
    const Scene::PrefabTemplate* held = library.FindByGuid(prefab);
    EXPECT_NE(held, nullptr) << "the prefab is not held";
    if (!held)
        return names;
    for (const ECS::EntityHandle entity : held->Entities)
    {
        if (const auto* name = library.GetWorld().GetComponent<Components::Name>(entity))
            names.emplace_back(name->View());
    }
    return names;
}

// Resolves each bound prefab GUID to its file, and each authored path under `folder`. When `rewritten` is
// set, it writes that prefab again with the root name "Write <n>" before the n-th GUID resolves: the name
// in a template tells which write of the file its build read.
class FolderResolver final : public Scene::ISceneAssetResolver
{
  public:
    std::filesystem::path folder;
    std::vector<std::pair<GUID, std::filesystem::path>> prefabs;
    std::filesystem::path rewritten;
    mutable int resolves = 0;

    std::filesystem::path GetAssetRoot() const override { return folder; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
    {
        return (folder / authoredPath).lexically_normal();
    }
    GUID ResolveGuid(const GUID& guid) const override { return guid; }
    GUID GetOrCreateAssetGuid(const std::filesystem::path&) override { return GUID::Null(); }
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& outPath, AssetType& outType) const override
    {
        for (const auto& [bound, path] : prefabs)
        {
            if (bound != guid)
                continue;
            ++resolves;
            if (!rewritten.empty())
                WriteText(rewritten, NamedPrefab("Write " + std::to_string(resolves)));
            outPath = path;
            outType = AssetType::Prefab;
            return true;
        }
        return false;
    }
    bool TryGetGuidAndType(const std::filesystem::path&, GUID&, AssetType&) const override { return false; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {folder}; }
};

class PrefabReferenceHoldTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        EnsureProbeRegistered();
        m_Resolver.folder = TestUtils::MakeUniqueTempDirectory("PrefabReferenceHoldTests");
        m_Options.Read.AssetResolver = &m_Resolver;
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Resolver.folder, ec);
    }

    // Writes the prefab file `file` with `text` and binds a new GUID to it.
    GUID WritePrefab(const std::string& file, std::string_view text)
    {
        const std::filesystem::path path = m_Resolver.folder / file;
        WriteText(path, text);
        const GUID guid = GUID::Derive(GUID::Null(), path.generic_string());
        m_Resolver.prefabs.emplace_back(guid, path);
        return guid;
    }

    // Holds in the test's library, for the test's world, the prefabs that one spawner entity each names.
    void Hold(const std::vector<GUID>& prefabs)
    {
        std::vector<ECS::EntityHandle> spawners;
        for (const GUID& prefab : prefabs)
        {
            const ECS::EntityHandle spawner = m_World.CreateEntity();
            HeldPrefabProbe probe{};
            probe.Prefab = Components::PrefabRef(prefab);
            m_World.AddComponentImmediate(spawner, probe);
            spawners.push_back(spawner);
        }
        Scene::HoldReferencedPrefabs(m_Library, m_World, m_Options, spawners);
    }

    std::vector<std::string> TemplateNames(const GUID& prefab) { return TemplateNamesIn(m_Library, prefab); }

    FolderResolver m_Resolver;
    Scene::SceneLoadOptions m_Options;
    Scene::PrefabLibrary m_Library;
    ECS::World m_World;
};

// Three prefabs that a scene's spawners name each place one nested prefab. The hold reads the nested
// file once: the nested file changes before each of the three resolves, and all three templates hold the
// first write.
TEST_F(PrefabReferenceHoldTests, ANestedPrefabThatThreeHeldPrefabsPlaceIsReadOnce)
{
    m_Resolver.rewritten = m_Resolver.folder / "Nested.prefab";
    const std::string placesNested = "[prefab version=1]\n"
                                     "[resource id=\"nested\" path=\"Nested.prefab\"]\n"
                                     "[entity id=\"root\"]\n"
                                     "[prefab id=\"inner\" source=\"nested\" parent=\"root\"]\n";
    const std::vector<GUID> outer = {WritePrefab("Barracks.prefab", placesNested),
                                     WritePrefab("Stable.prefab", placesNested),
                                     WritePrefab("Tower.prefab", placesNested)};

    Hold(outer);

    ASSERT_EQ(m_Resolver.resolves, 3);
    std::set<std::string> nestedReads;
    for (const GUID& prefab : outer)
    {
        for (const std::string& name : TemplateNames(prefab))
            nestedReads.insert(name);
    }
    EXPECT_EQ(nestedReads, (std::set<std::string>{"Write 1"})) << "each name is one read of the nested file";
}

// A held prefab file's [include] gives its [resource] sections to the prefab, as a top scene's include
// does: the nested prefab that the included resource names is placed in the template.
TEST_F(PrefabReferenceHoldTests, AHeldPrefabExpandsItsIncludes)
{
    WriteText(m_Resolver.folder / "Nested.prefab", NamedPrefab("Included nested"));
    WriteText(m_Resolver.folder / "Parts.scene", "[scene name=\"Parts\" version=1]\n"
                                                 "[resource id=\"nested\" path=\"Nested.prefab\"]\n");
    const GUID outer = WritePrefab("Outer.prefab", "[prefab version=1]\n"
                                                   "[include path=\"Parts.scene\"]\n"
                                                   "[entity id=\"root\"]\n"
                                                   "[prefab id=\"inner\" source=\"nested\" parent=\"root\"]\n");

    Hold({outer});

    EXPECT_EQ(TemplateNames(outer), (std::vector<std::string>{"Included nested"}));
    const Scene::PrefabTemplate* held = m_Library.FindByGuid(outer);
    ASSERT_NE(held, nullptr);
    const std::filesystem::path included = (m_Resolver.folder / "Parts.scene").lexically_normal();
    EXPECT_NE(std::find(held->Files.begin(), held->Files.end(), included), held->Files.end())
        << "a change of the included file does not rebuild the template";
}

// A held prefab file whose [include] climbs out of the resolver's one source folder builds no template. A prefab
// that includes a file in the folder is the control.
TEST_F(PrefabReferenceHoldTests, AHeldPrefabWhoseIncludeLeavesItsSourcesBuildsNoTemplate)
{
    const std::filesystem::path outside = TestUtils::MakeUniqueTempDirectory("PrefabReferenceHoldTestsOutside");
    WriteText(outside / "Parts.scene", "[scene name=\"Parts\" version=1]\n");
    WriteText(m_Resolver.folder / "Parts.scene", "[scene name=\"Parts\" version=1]\n");
    const GUID inside = WritePrefab("Inside.prefab", "[prefab version=1]\n"
                                                     "[include path=\"Parts.scene\"]\n"
                                                     "[entity id=\"root\"]\n");
    const GUID leaving = WritePrefab("Leaving.prefab", "[prefab version=1]\n"
                                                       "[include path=\"../" + outside.filename().string() +
                                                           "/Parts.scene\"]\n"
                                                           "[entity id=\"root\"]\n");

    Hold({inside});
    Hold({leaving});
    std::error_code ec;
    std::filesystem::remove_all(outside, ec);

    EXPECT_NE(m_Library.FindByGuid(inside), nullptr);
    EXPECT_EQ(m_Library.FindByGuid(leaving), nullptr);
}

// The engine's prefab library, which rebuilds a template when a file that its build read changes.
class IncludedFileRebuildTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_OriginalWorkingDirectory = std::filesystem::current_path();
        m_Workspace = TestUtils::MakeUniqueTempDirectory("IncludedFileRebuildTests");
        ApplicationConfig config{};
        config.WorkspaceDirectory = m_Workspace.string();
        config.AssetDirectory = "Assets";
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        scriptsConfig.enableHotReload = false;
        scriptsConfig.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        m_Library = EngineCore::GetInstance().TryGetPrefabLibrary();
        ASSERT_NE(m_Library, nullptr);
        m_Resolver.emplace(EngineCore::GetInstance().GetAssetManager(), EngineCore::GetInstance().GetResolvedAssetRoot(),
                           Scene::AssetManagerSceneResolver::UnknownFile::Register);
    }

    void TearDown() override
    {
        m_Resolver.reset();
        EngineCore::GetInstance().Shutdown();
        std::error_code ec;
        std::filesystem::current_path(m_OriginalWorkingDirectory, ec);
        std::filesystem::remove_all(m_Workspace, ec);
    }

    std::filesystem::path Write(const std::string& file, std::string_view text)
    {
        const auto path = (EngineCore::GetInstance().GetResolvedAssetRoot() / file).lexically_normal();
        std::filesystem::create_directories(path.parent_path());
        WriteText(path, text);
        return path;
    }

    Scene::SceneInstantiateResult Load(ECS::World& world, const std::filesystem::path& scene,
                                       const Scene::SceneInstantiateOptions& instantiate = {})
    {
        Scene::SceneReadOptions options{};
        options.AssetResolver = &*m_Resolver;
        options.AssetRootOverride = m_Resolver->GetAssetRoot();
        return Scene::ReadSceneInto(world, scene, options, instantiate);
    }

    std::filesystem::path m_OriginalWorkingDirectory;
    std::filesystem::path m_Workspace;
    Scene::PrefabLibrary* m_Library = nullptr;
    std::optional<Scene::AssetManagerSceneResolver> m_Resolver;
};

// The included file of a placed prefab names the prefab that the prefab nests. Each edit of the included
// file rebuilds the template: the template that the load built and the template that a rebuild built.
TEST_F(IncludedFileRebuildTests, AnEditOfAPrefabsIncludedFileRebuildsItsTemplate)
{
    for (const char* name : {"First", "Second", "Third"})
        Write(std::string(name) + ".prefab", NamedPrefab(name));
    const std::filesystem::path parts = Write("Parts.scene", PartsNaming("First.prefab"));
    const std::filesystem::path outerPath = Write("Outer.prefab", "[prefab version=1]\n"
                                                                  "[include path=\"Parts.scene\"]\n"
                                                                  "[entity id=\"root\"]\n"
                                                                  "[prefab id=\"inner\" source=\"nested\" parent=\"root\"]\n");
    const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(outerPath);
    ASSERT_TRUE(registered.IsOk());
    const GUID outer = registered.Value();
    ECS::World world;
    const auto loaded = Load(world, Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                       "[resource id=\"outer\" path=\"Outer.prefab\"]\n"
                                                       "[prefab id=\"outer\" source=\"outer\"]\n"));
    ASSERT_TRUE(loaded) << loaded.Error->message;
    ASSERT_EQ(TemplateNamesIn(*m_Library, outer), (std::vector<std::string>{"First"}));

    for (const char* name : {"Second", "Third"})
    {
        Write("Parts.scene", PartsNaming(std::string(name) + ".prefab"));
        const std::filesystem::path changed[] = {parts};
        m_Library->RebuildFiles(changed);
        EXPECT_EQ(TemplateNamesIn(*m_Library, outer), (std::vector<std::string>{name}));
    }
}

// The engine's resolver names the asset sources that the AssetManager mounts. A scene follows an [include] into a
// mounted package folder, and refuses an [include] of a file in the workspace outside its assets folder: an export
// ships and the watcher sees only the asset sources.
TEST_F(IncludedFileRebuildTests, AnIncludeIsFollowedIntoAMountedPackageAndRefusedOutsideTheAssets)
{
    const std::filesystem::path package = m_Workspace / "Package";
    std::filesystem::create_directories(package);
    WriteText(package / "Shared.scene", "[scene name=\"Shared\" version=1]\n");
    WriteText(m_Workspace / "Outside.scene", "[scene name=\"Outside\" version=1]\n");
    AssetSourceDesc source;
    source.Alias = "package";
    source.Root = package;
    source.RegisterFileWatcher = false;
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RegisterSource(source));
    Scene::AssetManagerSceneResolver resolver(EngineCore::GetInstance().GetAssetManager(),
                                              EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::Register);
    Scene::SceneReadOptions options{};
    options.AssetResolver = &resolver;
    options.AssetRootOverride = resolver.GetAssetRoot();

    ECS::World followedWorld;
    const auto followed = Scene::ReadSceneInto(
        followedWorld,
        Write("Packaged.scene", "[scene name=\"Packaged\" version=1]\n[include path=\"" +
                                    (package / "Shared.scene").generic_string() + "\"]\n"),
        options);
    EXPECT_TRUE(followed) << followed.Error->message;

    ECS::World refusedWorld;
    const auto refused =
        Scene::ReadSceneInto(refusedWorld,
                             Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"../Outside.scene\"]\n"),
                             options);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.Error->message,
              "The [include] on line 2 of Top.scene names Outside.scene, which is outside the project's assets and its "
              "packages. Move the file into the project's assets or into a package, or remove the [include], then "
              "load again.");
}

// Three placed prefabs each place one nested prefab. An edit of the nested file rebuilds the three templates,
// and the rebuild opens the nested file once.
TEST_F(IncludedFileRebuildTests, ARebuildOfThreePrefabsReadsTheirNestedPrefabOnce)
{
    const std::filesystem::path nested = Write("Nested.prefab", NamedPrefab("First"));
    std::string top = "[scene name=\"Top\" version=1]\n";
    for (const char* name : {"Barracks", "Stable", "Tower"})
    {
        Write(std::string(name) + ".prefab", "[prefab version=1]\n"
                                             "[resource id=\"nested\" path=\"Nested.prefab\"]\n"
                                             "[entity id=\"root\"]\n"
                                             "[prefab id=\"inner\" source=\"nested\" parent=\"root\"]\n");
        top += "[resource id=\"" + std::string(name) + "\" path=\"" + name + ".prefab\"]\n[prefab id=\"" + name +
               "\" source=\"" + name + "\"]\n";
    }
    ECS::World world;
    const auto loaded = Load(world, Write("Top.scene", top));
    ASSERT_TRUE(loaded) << loaded.Error->message;

    WriteText(nested, NamedPrefab("Second"));
    FileOpenRecorder::Start();
    const std::filesystem::path changed[] = {nested};
    m_Library->RebuildFiles(changed);
    std::uint64_t opens = 0;
    for (const RecordedFileOpen& file : FileOpenRecorder::Stop())
        opens += PathFromUtf8(file.Path).filename() == "Nested.prefab" ? file.Opens : 0;

    EXPECT_EQ(opens, 1u);
}

// Barracks, soldier, bullet: a placed prefab names one that no scene places, and that one names the next. A game spawns
// each of them.
class NamedPrefabTests : public IncludedFileRebuildTests
{
  protected:
    void SetUp() override
    {
        EnsureProbeRegistered();
        IncludedFileRebuildTests::SetUp();
    }

    // A prefab with one entity, whose field names `named` when it is not null.
    static std::string Naming(const GUID& named)
    {
        std::string text = "[prefab version=1]\n[entity id=\"root\"]\n";
        if (!named.IsNull())
            text += "HeldPrefabProbe.Prefab = [guid=\"" + named.ToString() + "\"]\n";
        return text;
    }

    // Writes the prefab file `file` and returns its identity, which stays when the file is written again.
    GUID WritePrefab(const std::string& file, std::string_view text)
    {
        const std::filesystem::path path = Write(file, text);
        const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(path);
        EXPECT_TRUE(registered.IsOk()) << file;
        return registered.IsOk() ? registered.Value() : GUID::Null();
    }

    // Writes the file again and reports the change, as the file watcher does.
    void Edit(const std::string& file, std::string_view text)
    {
        const GUID changed[] = {WritePrefab(file, text)};
        m_Library->RebuildChanged(changed);
        m_Library->CollectAtFrameBoundary();
    }

    // Opens a scene that places Barracks.prefab.
    void OpenCamp(ECS::World& world, const Scene::SceneInstantiateOptions& instantiate = {})
    {
        const auto loaded = Load(world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n"
                                                            "[resource id=\"b\" path=\"Barracks.prefab\"]\n"
                                                            "[prefab id=\"barracks\" source=\"b\"]\n"),
                                 instantiate);
        ASSERT_TRUE(loaded) << loaded.Error->message;
    }

    static bool Spawns(ECS::World& world, const GUID& prefab)
    {
        return Scene::SpawnPrefab(world, prefab, Components::Transform{}, {}).IsValid();
    }

    // Play and Stop, in the order of the editor. The game loads the scene file `next`, runs a frame, and does `inPlay`.
    void PlayAnotherScene(ECS::World& world, const std::filesystem::path& next, const std::function<void()>& inPlay)
    {
        const std::vector<std::uint8_t> snapshot = world.SerializeWorld();
        Scene::SetPrefabPropagationDeferred(world, true);
        const auto loaded = Load(world, next);
        ASSERT_TRUE(loaded) << loaded.Error->message;
        m_Library->CollectAtFrameBoundary();
        inPlay();
        world.DeserializeWorld(snapshot);
        world.ProcessCommands();
        Scene::SetPrefabPropagationDeferred(world, false);
        m_Library->CollectAtFrameBoundary();
    }

    std::filesystem::path WriteEmptyScene() { return Write("Next.scene", "[scene name=\"Next\" version=1]\n"); }
};

TEST_F(NamedPrefabTests, ANamedPrefabThatChangesBringsWhatItNamesAtEachDepth)
{
    const GUID spark = WritePrefab("Spark.prefab", Naming({}));
    const GUID bullet = WritePrefab("Bullet.prefab", Naming(spark));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World world;
    OpenCamp(world);
    ASSERT_FALSE(m_Library->FindByGuid(bullet));

    Edit("Soldier.prefab", Naming(bullet));
    EXPECT_TRUE(Spawns(world, soldier));
    EXPECT_TRUE(Spawns(world, bullet));
    EXPECT_TRUE(Spawns(world, spark));
}

TEST_F(NamedPrefabTests, ASceneThatIsOpenedAgainBringsWhatALoadedPrefabNames)
{
    const GUID bullet = WritePrefab("Bullet.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming(bullet));
    WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World world;
    OpenCamp(world);
    // The open clears the world and loads it in one frame, so each prefab is still in the library.
    OpenCamp(world);
    m_Library->CollectAtFrameBoundary();
    EXPECT_TRUE(Spawns(world, soldier));
    EXPECT_TRUE(Spawns(world, bullet));
}

TEST_F(NamedPrefabTests, APrefabThatAnotherWorldLoadedBringsWhatItNames)
{
    const GUID bullet = WritePrefab("Bullet.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming(bullet));
    WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World world;
    {
        ECS::World other;
        OpenCamp(other);
        OpenCamp(world);
    }
    m_Library->CollectAtFrameBoundary();
    EXPECT_TRUE(Spawns(world, soldier));
    EXPECT_TRUE(Spawns(world, bullet));
}

TEST_F(NamedPrefabTests, PrefabsThatNameEachOtherAreLoadedOnceAndGoWithTheScene)
{
    const GUID barracks = WritePrefab("Barracks.prefab", Naming({}));
    const GUID bullet = WritePrefab("Bullet.prefab", Naming(barracks));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming(bullet));
    ECS::World world;
    OpenCamp(world);
    Edit("Barracks.prefab", Naming(soldier));
    EXPECT_EQ(m_Library->GetResidentCount(), 3u);
    for (const GUID& prefab : {barracks, soldier, bullet})
        EXPECT_TRUE(Spawns(world, prefab));

    FileOpenRecorder::Start();
    Edit("Bullet.prefab", Naming(barracks));
    std::uint64_t opens = 0;
    for (const RecordedFileOpen& file : FileOpenRecorder::Stop())
        opens += PathFromUtf8(file.Path).extension() == ".prefab" ? file.Opens : 0;
    EXPECT_LE(opens, 2u) << "the edit reads and registers the changed file only";
    EXPECT_EQ(m_Library->GetResidentCount(), 3u);

    world.Clear();
    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetResidentCount(), 0u);
}

// An instance names another prefab than its file does. A spawn of the file's prefab names the one of the file.
TEST_F(NamedPrefabTests, APlacedPrefabBringsWhatItsFileNamesBesideTheOverrideOfTheInstance)
{
    const GUID archer = WritePrefab("Archer.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    const GUID barracks = WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World world;
    const auto loaded = Load(world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n"
                                                        "[resource id=\"b\" path=\"Barracks.prefab\"]\n"
                                                        "[prefab id=\"barracks\" source=\"b\"]\n"
                                                        "HeldPrefabProbe.Prefab = [guid=\"" +
                                                            archer.ToString() + "\"]\n"));
    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_TRUE(Spawns(world, archer));
    EXPECT_TRUE(Spawns(world, barracks));
    EXPECT_TRUE(Spawns(world, soldier));
}

// During Play the placed instances keep their version, and a spawn copies the newest one.
TEST_F(NamedPrefabTests, APrefabThatChangesDuringPlayBringsWhatItNames)
{
    const GUID bullet = WritePrefab("Bullet.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World world;
    OpenCamp(world);
    Scene::SetPrefabPropagationDeferred(world, true);
    Edit("Soldier.prefab", Naming(bullet));
    EXPECT_TRUE(Spawns(world, bullet));
    Scene::SetPrefabPropagationDeferred(world, false);
    m_Library->CollectAtFrameBoundary();
    EXPECT_TRUE(Spawns(world, bullet));
}

// The scene names Soldier, and Soldier names Bullet. Each file has an error when it is read first.
TEST_F(NamedPrefabTests, ANamedPrefabThatCannotBeReadIsLoadedWhenItsFileIsRepaired)
{
    constexpr std::string_view kBroken = "[prefab version=1]\n[entity id=\"root\"\n";
    const GUID bullet = WritePrefab("Bullet.prefab", kBroken);
    const GUID soldier = WritePrefab("Soldier.prefab", kBroken);
    ECS::World world;
    const auto loaded = Load(world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[entity id=\"spawner\"]\n"
                                                        "HeldPrefabProbe.Prefab = [guid=\"" +
                                                            soldier.ToString() + "\"]\n"));
    ASSERT_TRUE(loaded) << loaded.Error->message;
    ASSERT_EQ(m_Library->GetResidentCount(), 0u);

    Edit("Bullet.prefab", Naming({}));
    EXPECT_EQ(m_Library->GetResidentCount(), 0u) << "nothing that is loaded names Bullet yet";
    WritePrefab("Bullet.prefab", kBroken);
    Edit("Soldier.prefab", Naming(bullet));
    EXPECT_TRUE(Spawns(world, soldier));
    EXPECT_FALSE(m_Library->FindByGuid(bullet));
    Edit("Bullet.prefab", Naming({}));
    EXPECT_TRUE(Spawns(world, bullet));

    // The scene waits for nothing after it closes.
    WritePrefab("Soldier.prefab", kBroken);
    world.Clear();
    m_Library->CollectAtFrameBoundary();
    Edit("Soldier.prefab", Naming(bullet));
    EXPECT_EQ(m_Library->GetResidentCount(), 0u);
}

// The error is in a prefab that Soldier nests.
TEST_F(NamedPrefabTests, ANamedPrefabIsLoadedWhenAPrefabThatItNestsIsRepaired)
{
    WritePrefab("Weapon.prefab", "[prefab version=1]\n[entity id=\"root\"\n");
    const GUID soldier = WritePrefab("Soldier.prefab", "[prefab version=1]\n"
                                                       "[resource id=\"weapon\" path=\"Weapon.prefab\"]\n"
                                                       "[entity id=\"root\"]\n"
                                                       "[prefab id=\"weapon\" source=\"weapon\" parent=\"root\"]\n");
    WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World world;
    OpenCamp(world);
    ASSERT_FALSE(m_Library->FindByGuid(soldier));

    Edit("Weapon.prefab", Naming({}));
    EXPECT_TRUE(Spawns(world, soldier));
}

// The world still waits for Soldier after its field names another prefab.
TEST_F(NamedPrefabTests, ANamedPrefabThatStaysBrokenLogsEachErrorOnce)
{
    const GUID other = WritePrefab("Other.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", "[prefab version=1]\n[entity id=\"root\"\n");
    ECS::World world;
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines);
    const auto errors = [&lines]
    {
        Logger::Log::Flush();
        constexpr std::string_view kError = "a PrefabRef names a prefab that could not be loaded";
        return std::ranges::count_if(lines, [kError](const std::string& line)
                                     { return line.find(kError) != std::string::npos; });
    };
    const auto loaded = Load(world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[entity id=\"spawner\"]\n"
                                                        "HeldPrefabProbe.Prefab = [guid=\"" +
                                                            soldier.ToString() + "\"]\n"));
    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(errors(), 1);

    world.Query<ECS::Write<HeldPrefabProbe>>().Each([&other](ECS::EntityHandle, HeldPrefabProbe& probe)
                                                    { probe.Prefab = Components::PrefabRef(other); });
    Edit("Other.prefab", Naming({}));
    Edit("Other.prefab", Naming({}));
    EXPECT_EQ(errors(), 1);

    // Another error is news.
    Edit("Soldier.prefab", "[prefab version=1]\n[entity id=\"first\"]\n[entity id=\"second\"]\n");
    EXPECT_EQ(errors(), 2) << ::testing::PrintToString(lines);
}

TEST_F(NamedPrefabTests, AChangedPrefabBringsNothingToAWorldThatIsGone)
{
    const GUID bullet = WritePrefab("Bullet.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World kept;
    OpenCamp(kept);
    auto destroyed = std::make_unique<ECS::World>();
    OpenCamp(*destroyed);
    ECS::World cleared;
    OpenCamp(cleared);

    destroyed.reset();
    cleared.Clear();
    Edit("Soldier.prefab", Naming(bullet));
    EXPECT_EQ(m_Library->GetReferenceCount(EngineCore::GetInstance().GetResolvedAssetRoot() / "Bullet.prefab"), 1u);
    EXPECT_TRUE(Spawns(kept, bullet));
}

// The Inspector sets a field, or a paste brings an entity with one, after the scene was opened. Play loads the prefab.
TEST_F(NamedPrefabTests, TheStartOfPlayLoadsThePrefabOfAFieldThatWasSetAfterTheLoad)
{
    const GUID bullet = WritePrefab("Bullet.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming(bullet));
    ECS::World world;
    const auto loaded = Load(world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[entity id=\"spawner\"]\n"));
    ASSERT_TRUE(loaded) << loaded.Error->message;
    const ECS::EntityHandle spawner = world.CreateHandle(HeldPrefabProbe{Components::PrefabRef(soldier)});
    world.SetEntityEnabledImmediate(spawner, false);
    m_Library->CollectAtFrameBoundary();
    ASSERT_EQ(m_Library->GetResidentCount(), 0u);

    Scene::LoadNamedPrefabs(world);
    m_Library->CollectAtFrameBoundary();
    EXPECT_TRUE(Spawns(world, soldier));
    EXPECT_TRUE(Spawns(world, bullet));
}

// The game loads the next level, which does not name the prefabs of the open scene. Stop brings the open scene back,
// and the next Play spawns them.
TEST_F(NamedPrefabTests, StopAfterAnotherSceneGivesTheOpenSceneItsPrefabsBack)
{
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    const GUID barracks = WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World world;
    OpenCamp(world);
    PlayAnotherScene(world, WriteEmptyScene(),
                     [&] { EXPECT_FALSE(Spawns(world, barracks)) << "the built game did not load it for this level"; });
    EXPECT_TRUE(Spawns(world, barracks));
    EXPECT_TRUE(Spawns(world, soldier));

    world.Clear();
    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetResidentCount(), 0u) << "a prefab stays in memory after its scene is closed";
}

TEST_F(NamedPrefabTests, StopAfterAnotherSceneBringsTheChangesOfPlayToTheOpenScene)
{
    const GUID archer = WritePrefab("Archer.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    WritePrefab("Barracks.prefab", Naming(soldier));
    ECS::World world;
    OpenCamp(world);
    PlayAnotherScene(world, WriteEmptyScene(), [&] { Edit("Barracks.prefab", Naming(archer)); });

    const std::vector<ECS::EntityHandle> entities = world.GetAliveEntitiesSnapshot();
    ASSERT_EQ(entities.size(), 1u);
    EXPECT_EQ(world.GetComponent<HeldPrefabProbe>(entities.front())->Prefab.Guid, archer);
    EXPECT_EQ(m_Library->GetRetiredCount(), 0u);
}

// A restart of the level loads the open scene again.
TEST_F(NamedPrefabTests, StopAfterTheSameSceneWasLoadedAgainHoldsEachPrefabOnce)
{
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    const GUID barracks = WritePrefab("Barracks.prefab", Naming(soldier));
    const std::filesystem::path root = EngineCore::GetInstance().GetResolvedAssetRoot();
    ECS::World world;
    OpenCamp(world);
    for (int play = 0; play < 2; ++play)
    {
        PlayAnotherScene(world, root / "Camp.scene", [&] { EXPECT_TRUE(Spawns(world, soldier)); });
        EXPECT_TRUE(Spawns(world, barracks));
        EXPECT_EQ(m_Library->GetReferenceCount(root / "Barracks.prefab"), 1u);
        EXPECT_EQ(m_Library->GetReferenceCount(root / "Soldier.prefab"), 1u);
    }
}

// The open scene comes back during Play, and the game then loads the next level once more. A world that was never
// cleared has the first run of handles.
TEST_F(NamedPrefabTests, ARestoreDuringPlayTakesThePrefabsBackAtTheNextHold)
{
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    const GUID barracks = WritePrefab("Barracks.prefab", Naming(soldier));
    const std::filesystem::path root = EngineCore::GetInstance().GetResolvedAssetRoot();
    const std::filesystem::path next = WriteEmptyScene();
    for (const bool isClearedFirst : {true, false})
    {
        ECS::World world;
        OpenCamp(world, {.ClearWorldFirst = isClearedFirst});
        const std::vector<std::uint8_t> snapshot = world.SerializeWorld();
        Scene::SetPrefabPropagationDeferred(world, true);
        for (int level = 0; level < 2; ++level)
        {
            ASSERT_TRUE(Load(world, next));
            m_Library->CollectAtFrameBoundary();
            world.DeserializeWorld(snapshot);
            world.ProcessCommands();
            m_Library->Hold(world, *m_Library->FindByGuid(barracks));
            EXPECT_TRUE(Spawns(world, soldier)) << isClearedFirst << level;
        }
        Scene::SetPrefabPropagationDeferred(world, false);
        EXPECT_EQ(m_Library->GetReferenceCount(root / "Barracks.prefab"), 1u);
        EXPECT_EQ(m_Library->GetReferenceCount(root / "Soldier.prefab"), 1u);

        world.Clear();
        m_Library->CollectAtFrameBoundary();
        EXPECT_EQ(m_Library->GetResidentCount(), 0u) << "a prefab stays in memory after its scene is closed";
    }
}

TEST_F(NamedPrefabTests, AWorldThatIsDestroyedDuringPlayKeepsNoPrefab)
{
    WritePrefab("Barracks.prefab", Naming(WritePrefab("Soldier.prefab", Naming({}))));
    auto world = std::make_unique<ECS::World>();
    OpenCamp(*world);
    Scene::SetPrefabPropagationDeferred(*world, true);
    world->Clear();
    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetResidentCount(), 2u) << "Stop needs them";
    world.reset();
    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetResidentCount(), 0u);
}

// Stop resolves the kept scene data before it ends the deferral, and that can hold a prefab that is set aside.
TEST_F(NamedPrefabTests, StopBringsTheChangeOfPlayAlsoWhenTheRestoreHeldThePrefabFirst)
{
    const GUID archer = WritePrefab("Archer.prefab", Naming({}));
    const GUID soldier = WritePrefab("Soldier.prefab", Naming({}));
    const GUID barracks = WritePrefab("Barracks.prefab", Naming(soldier));
    for (const bool isHeldBetween : {false, true})
    {
        Edit("Barracks.prefab", Naming(soldier));
        ECS::World world;
        OpenCamp(world);
        const std::vector<std::uint8_t> snapshot = world.SerializeWorld();
        Scene::SetPrefabPropagationDeferred(world, true);
        ASSERT_TRUE(Load(world, WriteEmptyScene()));
        m_Library->CollectAtFrameBoundary();
        Edit("Barracks.prefab", Naming(archer));
        world.DeserializeWorld(snapshot);
        world.ProcessCommands();
        if (isHeldBetween)
            m_Library->Hold(world, *m_Library->FindByGuid(barracks));
        Scene::SetPrefabPropagationDeferred(world, false);
        m_Library->CollectAtFrameBoundary();
        const std::vector<ECS::EntityHandle> entities = world.GetAliveEntitiesSnapshot();
        ASSERT_EQ(entities.size(), 1u);
        EXPECT_EQ(world.GetComponent<HeldPrefabProbe>(entities.front())->Prefab.Guid, archer) << isHeldBetween;
    }
}

// The other scene does not wait for the prefab, so the repair of its file loads nothing before Stop.
TEST_F(NamedPrefabTests, APrefabThatIsRepairedDuringTheOtherSceneIsLoadedAtStop)
{
    for (const bool isAnotherSceneLoaded : {false, true})
    {
        const GUID bullet = WritePrefab("Bullet.prefab", "[prefab version=1]\n[entity id=\"root\"\n");
        const GUID soldier = WritePrefab("Soldier.prefab", Naming(bullet));
        WritePrefab("Barracks.prefab", Naming(soldier));
        ECS::World world;
        OpenCamp(world);
        const std::vector<std::uint8_t> snapshot = world.SerializeWorld();
        Scene::SetPrefabPropagationDeferred(world, true);
        if (isAnotherSceneLoaded)
            ASSERT_TRUE(Load(world, WriteEmptyScene()));
        m_Library->CollectAtFrameBoundary();
        Edit("Bullet.prefab", Naming({}));
        world.DeserializeWorld(snapshot);
        world.ProcessCommands();
        Scene::SetPrefabPropagationDeferred(world, false);
        m_Library->CollectAtFrameBoundary();
        EXPECT_TRUE(Spawns(world, bullet)) << isAnotherSceneLoaded;
        world.Clear();
        m_Library->CollectAtFrameBoundary();
    }
}

// A prefab file that gets another name or folder while a scene with its instances is open. The editor and the file
// watcher tell the registry of each move. They report the file as changed too, but the watcher can report a renamed
// folder without its files.
class MovedPrefabTests : public NamedPrefabTests
{
  protected:
    static std::filesystem::path PathOf(const std::string& file)
    {
        return (EngineCore::GetInstance().GetResolvedAssetRoot() / file).lexically_normal();
    }

    static std::string CrateWithLid(std::string_view name)
    {
        return "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\nName.value = \"" +
               std::string(name) + "\"\n";
    }

    static void Move(const std::string& from, const std::string& to)
    {
        std::filesystem::create_directories(PathOf(to).parent_path());
        // A scanner or an indexer can hold a new file for a moment.
        std::error_code error;
        ASSERT_TRUE(FileSystem::RenameWithRetry(PathOf(from), PathOf(to), {}, error)) << error.message();
        EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(PathOf(from), PathOf(to))) << to;
    }

    // Opens a scene that places each of `prefabs` by its GUID, as a saved scene does.
    void Open(ECS::World& world, std::span<const GUID> prefabs)
    {
        std::string text = "[scene name=\"Yard\" version=1]\n";
        for (const GUID& prefab : prefabs)
        {
            const std::string id = "p" + std::to_string(&prefab - prefabs.data());
            text += "[resource id=\"" + id + "\" path=\"Moved.prefab\" guid=\"" + prefab.ToString() +
                    "\"]\n[prefab id=\"placed_" + id + "\" source=\"" + id + "\"]\n";
        }
        const auto loaded = Load(world, Write("Yard.scene", text));
        ASSERT_TRUE(loaded) << loaded.Error->message;
    }

    // The crate of the scene has the name Box.prefab between two moves.
    void OpenACrateThatWasABox(ECS::World& world)
    {
        const GUID crate = WritePrefab("Crate.prefab", CrateWithLid("Crate"));
        Open(world, {{crate}});
        Move("Crate.prefab", "Box.prefab");
        Edit("Box.prefab", CrateWithLid("Crate"));
        Move("Box.prefab", "Case.prefab");
        Edit("Case.prefab", CrateWithLid("Crate"));
    }

    void ExpectABarrelAtBox(const GUID& barrel, const ECS::World& crates)
    {
        Edit("Box.prefab", CrateWithLid("New barrel"));
        ECS::World other;
        ASSERT_TRUE(Scene::PlacePrefab(other, barrel, Components::Transform{}, {}).IsValid());
        EXPECT_EQ(Lids(other), (std::vector<std::string>{"New barrel"}));
        EXPECT_EQ(Lids(crates), (std::vector<std::string>{"Crate"}));
    }

    // No change of a file reaches the library after the moves, as when a renamed folder is reported without its files.
    void ExpectAPlacedCrateIsHeldAfterABarrelTookItsName(bool isBarrelLoaded)
    {
        const GUID prefabs[] = {WritePrefab("Crate.prefab", CrateWithLid("Crate")),
                                WritePrefab("Barrel.prefab", CrateWithLid("Barrel"))};
        ECS::World world;
        Open(world, std::span(prefabs, isBarrelLoaded ? 2 : 1));
        Move("Crate.prefab", "Box.prefab");
        Move("Barrel.prefab", "Crate.prefab");
        ECS::World other;
        ASSERT_TRUE(Scene::PlacePrefab(other, prefabs[0], Components::Transform{}, {}).IsValid());
        world.Clear();
        m_Library->CollectAtFrameBoundary();
        EXPECT_TRUE(Spawns(other, prefabs[0]));
        // The placed crate takes the change. The spawned one stays as it is.
        Edit("Box.prefab", CrateWithLid("New crate"));
        EXPECT_EQ(Lids(other), (std::vector<std::string>{"New crate", "Crate"}));
    }

    // The names of the lids in `world`, in the order of the scene.
    static std::vector<std::string> Lids(const ECS::World& world)
    {
        std::vector<std::string> names;
        for (const ECS::EntityHandle entity : world.GetAliveEntitiesSnapshot())
        {
            if (world.HasComponent<Components::Parent>(entity))
                names.emplace_back(world.GetComponent<Components::Name>(entity)->View());
        }
        return names;
    }

    std::string Save(ECS::World& world)
    {
        Scene::SceneWriteOptions options;
        options.assetResolver = &*m_Resolver;
        const auto written = Scene::WriteSceneFile(world, PathOf("Saved.scene"), options);
        EXPECT_TRUE(written) << written.Error->message;
        std::string text;
        EXPECT_TRUE(Scene::ReadTextFile(PathOf("Saved.scene"), text));
        return text;
    }
};

TEST_F(MovedPrefabTests, AMovedPrefabStillChangesItsInstances)
{
    const GUID crate = WritePrefab("Props/Crate.prefab", CrateWithLid("First"));
    ECS::World world;
    Open(world, {{crate}});
    ASSERT_EQ(Lids(world), (std::vector<std::string>{"First"}));

    struct
    {
        const char* From;
        const char* To;
        const char* File;
    } const moves[] = {{"Props/Crate.prefab", "Props/Box.prefab", "Props/Box.prefab"},
                       {"Props/Box.prefab", "Yard/Box.prefab", "Yard/Box.prefab"},
                       {"Yard", "Harbor", "Harbor/Box.prefab"}};
    for (const auto& move : moves)
    {
        Move(move.From, move.To);
        Edit(move.File, CrateWithLid(move.File));
        EXPECT_EQ(Lids(world), (std::vector<std::string>{move.File}));
        EXPECT_EQ(m_Library->GetReferenceCount(PathOf(move.File)), 1u);
        const std::string saved = Save(world);
        EXPECT_EQ(saved.find("lid/"), std::string::npos) << "the save made the old value an override:\n" << saved;
    }
}

TEST_F(MovedPrefabTests, AMovedNestedPrefabStillChangesTheInstancesOfTheOuterOne)
{
    const GUID crate = WritePrefab("Crate.prefab", CrateWithLid("First"));
    const GUID cart =
        WritePrefab("Cart.prefab", "[prefab version=1]\n[resource id=\"crate\" path=\"Crate.prefab\" guid=\"" +
                                       crate.ToString() +
                                       "\"]\n[entity id=\"root\"]\n"
                                       "[prefab id=\"load\" source=\"crate\" parent=\"root\"]\n");
    ECS::World world;
    Open(world, {{cart}});
    Move("Crate.prefab", "Props/Box.prefab");
    Edit("Props/Box.prefab", CrateWithLid("Second"));
    const std::vector<std::string> names = Lids(world);
    EXPECT_NE(std::ranges::find(names, "Second"), names.end());
}

// Two moves can swap the files of two prefabs before the library hears of one.
TEST_F(MovedPrefabTests, PrefabsThatSwapTheirFilesKeepTheirInstances)
{
    const GUID prefabs[] = {WritePrefab("Crate.prefab", CrateWithLid("Crate")),
                            WritePrefab("Barrel.prefab", CrateWithLid("Barrel"))};
    ECS::World world;
    Open(world, prefabs);
    Move("Crate.prefab", "Swap.prefab");
    Move("Barrel.prefab", "Crate.prefab");
    Move("Swap.prefab", "Barrel.prefab");
    Edit("Barrel.prefab", CrateWithLid("New crate"));
    EXPECT_EQ(Lids(world), (std::vector<std::string>{"New crate", "Barrel"}));
    Edit("Crate.prefab", CrateWithLid("New barrel"));
    EXPECT_EQ(Lids(world), (std::vector<std::string>{"New crate", "New barrel"}));
}

// The registry keeps the GUID from before the move, and a scene that is loaded after it has the GUID of the new path.
TEST_F(MovedPrefabTests, AMovedPrefabIsOneForScenesOpenedBeforeAndAfterTheMove)
{
    const GUID crate = WritePrefab("Crate.prefab", CrateWithLid("First"));
    ECS::World before;
    ECS::World after;
    Open(before, {{crate}});
    Move("Crate.prefab", "Box.prefab");
    for (const char* name : {"Opened before the report", "Opened after it"})
    {
        after.Clear();
        Open(after, {{crate}});
        m_Library->CollectAtFrameBoundary();
        EXPECT_EQ(m_Library->GetResidentCount(), 1u) << name;
        Edit("Box.prefab", CrateWithLid(name));
        EXPECT_EQ(Lids(before), (std::vector<std::string>{name}));
        EXPECT_EQ(Lids(after), (std::vector<std::string>{name}));
    }
    before.Clear();
    m_Library->CollectAtFrameBoundary();
    EXPECT_TRUE(Spawns(after, crate));
}

// A registration under the name of the project gives a moved file the GUID of its new path.
TEST_F(MovedPrefabTests, AMovedPrefabThatGetsTheGuidOfItsNewPathStillChangesItsInstances)
{
    const GUID crate = WritePrefab("Crate.prefab", CrateWithLid("First"));
    ECS::World before;
    Open(before, {{crate}});
    Move("Crate.prefab", "Box.prefab");
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(PathOf("Box.prefab"), "project"));
    ASSERT_NE(registry.GetAssetGUID(PathOf("Box.prefab")), crate);

    ECS::World after;
    Open(after, {{crate}});
    Edit("Box.prefab", CrateWithLid("Second"));
    EXPECT_EQ(Lids(before), (std::vector<std::string>{"Second"}));
    EXPECT_EQ(Lids(after), (std::vector<std::string>{"Second"}));
    EXPECT_EQ(m_Library->GetResidentCount(), 1u);
}

// The library has not heard of the moves when the scene is loaded.
TEST_F(MovedPrefabTests, AScenePlacesThePrefabThatIsAtAPathNow)
{
    const GUID crate = WritePrefab("Crate.prefab", CrateWithLid("Crate"));
    const GUID barrel = WritePrefab("Barrel.prefab", CrateWithLid("Barrel"));
    ECS::World open;
    Open(open, {{crate}});
    Move("Crate.prefab", "Swap.prefab");
    Move("Barrel.prefab", "Crate.prefab");
    Move("Swap.prefab", "Barrel.prefab");
    ECS::World world;
    Open(world, {{barrel, crate}});
    EXPECT_EQ(Lids(world), (std::vector<std::string>{"Barrel", "Crate"}));
}

// The barrel takes the name that the crate had. Its GUID then has a redirect to the one of the crate.
TEST_F(MovedPrefabTests, APrefabDoesNotTakeTheFileOfAnotherOne)
{
    const GUID prefabs[] = {WritePrefab("Crate.prefab", CrateWithLid("Crate")),
                            WritePrefab("Barrel.prefab", CrateWithLid("Barrel"))};
    ECS::World world;
    Open(world, prefabs);
    Move("Crate.prefab", "Box.prefab");
    Move("Barrel.prefab", "Crate.prefab");
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(PathOf("Box.prefab"), "project"));
    Edit("Box.prefab", CrateWithLid("New crate"));
    EXPECT_EQ(Lids(world), (std::vector<std::string>{"New crate", "Barrel"}));
}

TEST_F(MovedPrefabTests, APrefabIsPlacedAfterALoadedOneTookItsName)
{
    const GUID crate = WritePrefab("Crate.prefab", CrateWithLid("Crate"));
    const GUID barrel = WritePrefab("Barrel.prefab", CrateWithLid("Barrel"));
    ECS::World world;
    Open(world, {{barrel}});
    Move("Crate.prefab", "Box.prefab");
    Move("Barrel.prefab", "Crate.prefab");
    Edit("Crate.prefab", CrateWithLid("New barrel"));
    ECS::World other;
    const GUID box = EngineCore::GetInstance().GetAssetManager().GetRegistry().ResolveGuid(crate);
    ASSERT_TRUE(Scene::PlacePrefab(other, box, Components::Transform{}, {}).IsValid());
    EXPECT_EQ(Lids(other), (std::vector<std::string>{"Crate"}));
    EXPECT_EQ(Lids(world), (std::vector<std::string>{"New barrel"}));
}

TEST_F(MovedPrefabTests, ANewPrefabIsPlacedAtANameThatALoadedOneHad)
{
    ECS::World world;
    OpenACrateThatWasABox(world);
    ExpectABarrelAtBox(WritePrefab("Box.prefab", CrateWithLid("Barrel")), world);
}

TEST_F(MovedPrefabTests, AMovedPrefabIsPlacedAtANameThatALoadedOneHad)
{
    const GUID barrel = WritePrefab("Barrel.prefab", CrateWithLid("Barrel"));
    ECS::World world;
    OpenACrateThatWasABox(world);
    Move("Barrel.prefab", "Box.prefab");
    ExpectABarrelAtBox(EngineCore::GetInstance().GetAssetManager().GetRegistry().ResolveGuid(barrel), world);
}

TEST_F(MovedPrefabTests, APlacedPrefabIsHeldAlsoWhenAnotherOneTookItsName)
{
    ExpectAPlacedCrateIsHeldAfterABarrelTookItsName(false);
}

TEST_F(MovedPrefabTests, APlacedPrefabIsHeldAlsoWhenALoadedOneTookItsName)
{
    ExpectAPlacedCrateIsHeldAfterABarrelTookItsName(true);
}

TEST_F(MovedPrefabTests, APrefabThatIsNamedAfterASwapIsHeld)
{
    const GUID prefabs[] = {WritePrefab("Crate.prefab", CrateWithLid("Crate")),
                            WritePrefab("Barrel.prefab", CrateWithLid("Barrel"))};
    ECS::World world;
    Open(world, prefabs);
    Move("Crate.prefab", "Swap.prefab");
    Move("Barrel.prefab", "Crate.prefab");
    Move("Swap.prefab", "Barrel.prefab");
    ECS::World other;
    const auto loaded = Load(other, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[entity id=\"spawner\"]\n"
                                                        "HeldPrefabProbe.Prefab = [guid=\"" +
                                                            prefabs[0].ToString() + "\"]\n"));
    ASSERT_TRUE(loaded) << loaded.Error->message;
    world.Clear();
    m_Library->CollectAtFrameBoundary();
    EXPECT_TRUE(Spawns(other, prefabs[0]));
}

TEST_F(MovedPrefabTests, ASceneFromBetweenTwoMovesFollowsItsPrefab)
{
    const GUID crate = WritePrefab("Crate.prefab", CrateWithLid("Crate"));
    ECS::World first;
    Open(first, {{crate}});
    Move("Crate.prefab", "Box.prefab");
    // This scene names the crate by the GUID of Box.prefab.
    ECS::World between;
    Open(between, {{crate}});
    Move("Box.prefab", "Case.prefab");
    Edit("Case.prefab", CrateWithLid("New"));
    EXPECT_EQ(Lids(between), (std::vector<std::string>{"New"}));
}

TEST_F(MovedPrefabTests, ALoadedPrefabKeepsItsInstancesAtANameThatAnotherOneHad)
{
    const GUID prefabs[] = {WritePrefab("Crate.prefab", CrateWithLid("Crate")),
                            WritePrefab("Barrel.prefab", CrateWithLid("Barrel"))};
    ECS::World world;
    Open(world, prefabs);
    Move("Crate.prefab", "Box.prefab");
    Edit("Box.prefab", CrateWithLid("Second"));
    Move("Box.prefab", "Case.prefab");
    Move("Barrel.prefab", "Box.prefab");
    Edit("Case.prefab", CrateWithLid("Third"));
    EXPECT_EQ(Lids(world), (std::vector<std::string>{"Third", "Barrel"}));
    Edit("Box.prefab", CrateWithLid("New barrel"));
    EXPECT_EQ(Lids(world), (std::vector<std::string>{"Third", "New barrel"}));
}

TEST_F(MovedPrefabTests, APrefabThatMovesInPlayComesBackAtStop)
{
    const GUID crate = WritePrefab("Crate.prefab", CrateWithLid("First"));
    ECS::World world;
    Open(world, {{crate}});
    PlayAnotherScene(world, WriteEmptyScene(),
                     [&]
                     {
                         Move("Crate.prefab", "Box.prefab");
                         Edit("Box.prefab", CrateWithLid("Second"));
                     });
    EXPECT_EQ(Lids(world), (std::vector<std::string>{"Second"}));
    EXPECT_EQ(m_Library->GetReferenceCount(PathOf("Box.prefab")), 1u);
    EXPECT_EQ(m_Library->GetResidentCount(), 1u);
}

TEST_F(MovedPrefabTests, AnApplyWritesTheFileOfAMovedFolder)
{
    const GUID crate = WritePrefab("Props/Crate.prefab", CrateWithLid("First"));
    ECS::World world;
    Open(world, {{crate}});
    Move("Props", "Yard");
    for (const ECS::EntityHandle entity : world.GetAliveEntitiesSnapshot())
    {
        if (!world.HasComponent<Components::Parent>(entity))
            continue;
        *world.GetComponentForWrite<Components::Name>(entity) = Components::MakeName("Mine");
        const Scene::PrefabOverrideTarget target{entity, {Scene::PrefabOverrideKind::Field, "Name", "value"}};
        std::vector<Scene::PrefabFileEdit> edits;
        std::vector<Scene::PrefabOverrideTarget> forgotten;
        std::string error;
        EXPECT_TRUE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error)) << error;
    }
    std::string written;
    EXPECT_TRUE(Scene::ReadTextFile(PathOf("Yard/Crate.prefab"), written));
    EXPECT_NE(written.find("Mine"), std::string::npos) << written;
}

} // namespace
} // namespace GameEngine
