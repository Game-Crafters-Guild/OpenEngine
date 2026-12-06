// The hold of the prefabs that PrefabRef fields name: the files each hold reads, and the [include]
// sections of a held prefab file.

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/AssetRef.h"
#include "Components/Name.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Reflection.h"
#include "ECS/World.h"
#include "FileSystem/FileOpenRecorder.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "SceneProbeRegistration.h"
#include "Scripting/ScriptsConfig.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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
        static const bool registered = []
        {
            RegisterProbe<HeldPrefabProbe>("HeldPrefabProbe");
            return true;
        }();
        ASSERT_TRUE(registered);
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

    Scene::SceneInstantiateResult Load(ECS::World& world, const std::filesystem::path& scene)
    {
        Scene::SceneReadOptions options{};
        options.AssetResolver = &*m_Resolver;
        options.AssetRootOverride = m_Resolver->GetAssetRoot();
        return Scene::ReadSceneInto(world, scene, options);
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

} // namespace
} // namespace GameEngine
