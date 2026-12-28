// The missing-asset tracker queues one rescan per frame for a changed-file batch after which a used asset came back
// or lost its record, and notifies only when the set of missing assets changed.
// Clearing a missing asset is one undo step, and it clears no reference to an asset that came back.
// Play and Stop walk no scene, unless a scan ran during Play. A built-in primitive mesh or material is never missing.
// A scan reads the schemas once for each archetype, asks the registry once for each asset, and reads the registry's
// records only when an asset is missing. A scan after the first reads only the chunks that changed, and everything when
// the registry or the clip store changed.
// The components that a module load gives the scene are scanned once.

#include <gtest/gtest.h>

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "AssetDatabase/IAssetStore.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetsDataProviders.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/GameLogicGraphRef.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Rendering/PostProcessEffects/BloomEffect.h"
#include "Components/Rendering/Skybox.h"
#include "Components/SceneLostPrefab.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Spline/SplineFence.h"
#include "Core/DeferredActionQueue.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Reflection.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Hierarchy/HierarchyEnableState.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "EngineLogCapture.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Memory/AllocationCountScope.h"
#include "MissingAssetTracker.h"
#include "MissingAssets/SceneAssetReader.h"
#include "PlayMode/PlayModeManager.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/SceneSchemaRegistry.h"
#include "SceneProbeRegistration.h"
#include "ScopedGameModule.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace MissingAssetTrackerTestTypes
{
// A component that a hand-written schema saves under another name than its type's.
struct WalkProbe
{
    GUID Asset;
    bool IsSaved = true;
};

// Two reflected components that no hand-written schema saves, as those of a game's module. Only the first names an asset.
struct ReflectedGraphHolder
{
    Components::AssetRef<AssetType::Graph> Graph;
};

struct ReflectedCounter
{
    std::uint32_t Count = 0;
};
} // namespace MissingAssetTrackerTestTypes

GE_REFLECT(MissingAssetTrackerTestTypes::ReflectedGraphHolder, Graph);
GE_REFLECT(MissingAssetTrackerTestTypes::ReflectedCounter, Count);

// A component of a module that loads after the scene. One test registers it, because a registration is process-wide.
struct LateGraphHolder
{
    Components::AssetRef<AssetType::Graph> Graph;
};
GE_REFLECT(LateGraphHolder, Graph);

namespace
{
using MissingAssetTrackerTestTypes::ReflectedCounter;
using MissingAssetTrackerTestTypes::ReflectedGraphHolder;
using MissingAssetTrackerTestTypes::WalkProbe;

// Counts the times that a caller asks which component the schema writes, and the entities that a caller reads.
class WalkProbeSchema : public Scene::ISceneComponentSchema
{
  public:
    static inline int s_TypeReads = 0;
    static inline int s_EntityReads = 0;

    std::string_view GetComponentName() const override { return "MissingAssetWalkProbeToken"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        ++s_TypeReads;
        return ECS::GetComponentTypeId<WalkProbe>();
    }
    void Serialize(const ECS::World&, ECS::EntityHandle, const Scene::SceneWriteContext&,
                   std::vector<std::string>&) const override
    {
    }
    bool IsSavedState(const ECS::World& world, ECS::EntityHandle entity) const override
    {
        return world.GetComponent<WalkProbe>(entity)->IsSaved;
    }
    bool ApplyProperty(ECS::World&, ECS::EntityHandle, const Scene::SceneReadContext&, std::string_view,
                       std::string_view, std::string*) const override
    {
        return false;
    }
    void EnumerateAssetReferences(const ECS::World& world, ECS::EntityHandle entity,
                                  const AssetRefVisitor& visit) const override
    {
        ++s_EntityReads;
        visit(world.GetComponent<WalkProbe>(entity)->Asset, AssetType::Graph, {}, "asset");
    }
};

// A schema that breaks the rule of ISceneComponentSchema::EnumerateAssetReferences: it reads a second component, which
// GetOtherSourceTypes does not name.
class TwoComponentProbeSchema final : public WalkProbeSchema
{
  public:
    bool IsSavedState(const ECS::World& world, ECS::EntityHandle entity) const override
    {
        return world.GetComponent<ReflectedCounter>(entity)->Count == 0;
    }
};

// A schema that writes its lines for an entity without its own component too, and names the asset of that other one.
class OtherSourceProbeSchema final : public WalkProbeSchema
{
  public:
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<ReflectedCounter>(); }
    std::span<const ECS::ComponentTypeId> GetOtherSourceTypes() const override
    {
        static const std::array types{ECS::GetComponentTypeId<WalkProbe>()};
        return types;
    }
};

// Gives the reflected component `T` its field table, as the registration of a game's module does.
template <typename T>
void RegisterFields()
{
    ECS::ComponentFieldRegistry::Register(ECS::GetComponentTypeId<T>(), ECS::Reflection<T>::Fields,
                                          ECS::ComponentTypeName<T>());
}

EngineCore& StartedEngine()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
    {
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        EXPECT_TRUE(engine.Initialize(config));
    }
    // The scan registers files too, so it ends before a test registers and removes its own.
    engine.GetAssetManager().WaitForStartupScan();
    return engine;
}

// An asset of the project of the engine, with its file. The tests share the engine, so the folder of the files stays
// until the end of the program.
GUID RegisterFile(AssetRegistry& registry, const std::filesystem::path& name, AssetType type,
                  const GUID& guid = GUID::Generate())
{
    static std::map<std::filesystem::path, TestUtils::ScopedTempDir> folders;
    const std::filesystem::path root = registry.GetAssetRoot();
    const std::string folderName = "MissingAssetTrackerTests-" + GUID::Generate().ToString();
    const TestUtils::ScopedTempDir& folder = folders.try_emplace(root, root / folderName).first->second;

    AssetMetadata meta{};
    meta.Guid = guid;
    meta.Type = type;
    meta.Name = name.stem().string();
    meta.Extension = name.extension().string();
    meta.Path = folder.Path() / name;
    std::ofstream(meta.Path.OnDisk(), std::ios::binary) << "{}";
    EXPECT_TRUE(registry.RegisterAssetMetadata(meta));
    return meta.Guid;
}

GUID RegisterGraph(AssetRegistry& registry, const std::string& name, const GUID& guid = GUID::Generate())
{
    return RegisterFile(registry, name + ".graph", AssetType::Graph, guid);
}

// The file of `asset` and its record go away.
void RemoveFile(AssetRegistry& registry, const GUID& asset)
{
    AssetMetadata meta;
    ASSERT_TRUE(registry.TryGetAssetMetadata(asset, meta));
    ASSERT_TRUE(std::filesystem::remove(meta.Path));
    registry.UnregisterAsset(asset);
}

ECS::EntityHandle AddReferrer(ECS::World& world, const GUID& graph)
{
    Components::GameLogicGraphRef reference{};
    reference.graphGuid = Components::AssetRef<AssetType::Graph>(graph);
    const ECS::EntityHandle referrer = world.CreateEntity();
    world.AddComponentImmediate(referrer, reference);
    return referrer;
}

// `Former` redirects to `Missing`, as after a rename, and no file has either GUID.
struct RenamedMissingAsset
{
    AssetRegistry& Registry;
    GUID Missing = GUID::Generate();
    GUID Former = GUID::Generate();

    explicit RenamedMissingAsset(AssetRegistry& registry) : Registry(registry)
    {
        EXPECT_TRUE(Registry.AddRedirect(Former, Missing));
    }
    ~RenamedMissingAsset()
    {
        Registry.UnregisterAsset(Former);
        EXPECT_TRUE(Registry.RemoveRedirect(Former));
    }
    RenamedMissingAsset(const RenamedMissingAsset&) = delete;
    RenamedMissingAsset& operator=(const RenamedMissingAsset&) = delete;
};

// A scene with one entity that references `graph`, and a tracker bound to it after one scan.
struct ScannedScene
{
    ECS::World World;
    DeferredActionQueue PreUiActions;
    Editor::EditorChangeNotifications Changes;
    Editor::UndoRedoService Undo;
    EditorContext Context{};
    MissingAssetTracker Tracker;
    ECS::EntityHandle Referrer{};
    int Notifications = 0;
    MissingAssetTracker::Subscription Subscription;

    ScannedScene(AssetManager& assets, const GUID& graph)
    {
        Referrer = AddReferrer(World, graph);
        Context.World = &World;
        Context.Assets = &assets;
        Context.ChangeNotifications = &Changes;
        Context.UndoRedo = &Undo;
        Tracker.Bind(&Context, &PreUiActions);
        Tracker.RescanActive();
        Subscription = Tracker.AddListener([this]() { ++Notifications; });
    }
};

// The sorted names of the tiles that the Assets panel shows in `directory`.
struct FolderTiles
{
    std::vector<std::string> Files;
    std::vector<std::string> LostAssets;
};

FolderTiles TilesOf(MissingAssetTracker& tracker, const std::filesystem::path& assetsRoot,
                    const std::filesystem::path& directory)
{
    AssetsGridDataProvider folder;
    folder.SetAssetsRoot(assetsRoot);
    folder.SetMissingAssetTracker(&tracker);
    folder.LoadDirectory(directory);
    FolderTiles tiles;
    for (int index = 0; index < folder.GetItemCount(); ++index)
    {
        const GridId id = folder.GetItemId(index);
        if (!AssetsGridDataProvider::IsUpEntry(id))
            (folder.IsPhantom(id) ? tiles.LostAssets : tiles.Files).emplace_back(folder.GetLabel(id));
    }
    std::ranges::sort(tiles.Files);
    std::ranges::sort(tiles.LostAssets);
    return tiles;
}

Components::SceneSubsceneInstance InstanceOfScene(const GUID& scene)
{
    Components::SceneSubsceneInstance instance{};
    scene.ToString().copy(instance.sourceGuid, sizeof(instance.sourceGuid) - 1);
    return instance;
}

// The probes that a scan of `scene` reads.
int ProbeReadsOfAScan(ScannedScene& scene)
{
    WalkProbeSchema::s_EntityReads = 0;
    scene.Tracker.RescanActive();
    return WalkProbeSchema::s_EntityReads;
}

// What a user sees of the missing assets of `tracker`, in the order of the list.
std::vector<std::string> RowsOf(const MissingAssetTracker& tracker)
{
    std::vector<std::string> rows;
    for (const MissingAssetEntry& entry : tracker.GetMissing())
        rows.push_back(std::string(entry.Guid.ToString()) + " " + entry.ComponentName + "." + entry.PropertyName + " " +
                       std::to_string(entry.EntityCount));
    return rows;
}

// The allocations of a scan of `scene` on this thread, after a scan that fills the caches.
std::uint64_t AllocationsOfAScan(ScannedScene& scene)
{
    scene.Tracker.RescanActive();
    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    scene.Tracker.RescanActive();
    return allocations.Count();
}

// Starts `assets` on `root` with a project source that keeps a record of each removed file: the registry's last known
// path. The source keeps identity in its journal, so the record rests there, and it does no cleanup.
void MountProjectThatKeepsRemovedAssets(AssetManager& assets, const std::filesystem::path& root)
{
    ASSERT_TRUE(assets.Initialize(root, nullptr, root / "AssetDatabase.assetdb", root / ".Cache" / "AssetDatabase"));
    AssetRegistry& registry = assets.GetRegistry();
    ASSERT_TRUE(registry.SaveToFile({}));
    ASSERT_TRUE(registry.UnregisterSource("project"));
    AssetSourceDesc desc;
    desc.Alias = "project";
    desc.Root = root;
    desc.DerivedIdentity = false;
    desc.AuthoritativeDbFile = root / "AssetDatabase.assetdb";
    desc.Priority = 100;
    desc.TracksTombstones = true;
    desc.AggressiveTombstoneCleanup = false;
    ASSERT_TRUE(registry.RegisterSource(desc));
    registry.WaitForStartupScan("project");
}

// Writes the material `relative` below the asset root of `assets`, registers it, and removes its file and its record.
GUID RegisterAndRemoveMaterial(AssetManager& assets, const std::filesystem::path& relative)
{
    AssetRegistry& registry = assets.GetRegistry();
    const std::filesystem::path path = registry.GetAssetRoot() / relative;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << "{}";
    EXPECT_TRUE(registry.RegisterAsset(path));
    const GUID removed = registry.GetAssetGUID(path);
    EXPECT_TRUE(std::filesystem::remove(path));
    EXPECT_TRUE(registry.TryUnregisterAssetByPath(path));
    return removed;
}

// The play-mode manager on `scene`'s world: Play and Stop as the toolbar runs them.
struct PlaySession
{
    Editor::UndoRedoService Undo;
    Editor::PlayModeManager PlayMode;

    explicit PlaySession(ScannedScene& scene) { Attach(scene); }

    // `resolveManagedHooks` binds the managed Play hooks in place of the script runtime.
    PlaySession(ScannedScene& scene, Editor::PlayModeManager::ManagedHookResolver resolveManagedHooks)
        : PlayMode(&Editor::ReadScriptBuildSnapshot, std::move(resolveManagedHooks))
    {
        Attach(scene);
    }

    void Attach(ScannedScene& scene)
    {
        PlayMode.SetUndoRedo(&Undo);
        PlayMode.SetChangeNotifications(&scene.Changes);
        PlayMode.SetWorld(&scene.World);
    }
};

// Managed Play hooks that do nothing and report success, as a game with no start code.
int32_t ManagedHookSucceeds()
{
    return 0;
}

int32_t ManagedTickSucceeds(float)
{
    return 0;
}

Editor::PlayModeManager::ManagedPlayModeHooks BoundManagedHooks()
{
    Editor::PlayModeManager::ManagedPlayModeHooks hooks;
    hooks.Enter = reinterpret_cast<void*>(&ManagedHookSucceeds);
    hooks.Exit = reinterpret_cast<void*>(&ManagedHookSucceeds);
    hooks.Tick = reinterpret_cast<void*>(&ManagedTickSucceeds);
    return hooks;
}

} // namespace

TEST(MissingAssetTrackerTests, ABatchOfUnreferencedFilesNeitherRescansNorNotifies)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "Patrol"));
    const uint32_t version = scene.Tracker.GetVersion();

    const GUID unrelated = RegisterGraph(assets.GetRegistry(), "Unrelated");
    assets.FilesChanged.Invoke(std::span<const GUID>(&unrelated, 1));
    scene.PreUiActions.FlushOnce();

    EXPECT_EQ(scene.Notifications, 0);
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "an unrelated batch does not walk the scene";
}

TEST(MissingAssetTrackerTests, RemovingAReferencedAssetNotifiesOnce)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID graph = RegisterGraph(assets.GetRegistry(), "Guard");
    ScannedScene scene(assets, graph);

    RemoveFile(assets.GetRegistry(), graph);
    assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
    scene.PreUiActions.FlushOnce();
    assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
    scene.PreUiActions.FlushOnce();

    EXPECT_EQ(scene.Notifications, 1) << "the second batch leaves the missing set as it is";
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(graph));
}

// A branch switch takes an asset of the open scene away and gives its name to another file, and a person deletes an
// asset. The log has one warning for each, with the entities that use it, and none for an asset that nobody uses or for
// one that the scene missed before.
TEST(MissingAssetTrackerTests, AnAssetThatGoesAwayIsNamedOnceWithItsUsers)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID gate = RegisterGraph(registry, "Gate");
    const GUID door = RegisterGraph(registry, "Door");
    const GUID unused = RegisterGraph(registry, "Cellar");
    ScannedScene scene(assets, gate);
    AddReferrer(scene.World, gate);
    AddReferrer(scene.World, door);
    AddReferrer(scene.World, GUID::Generate());
    scene.Context.OpenSceneName = [] { return std::string("Courtyard"); };

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    scene.Tracker.RescanActive();
    for (const GUID& gone : {gate, door, unused})
        RemoveFile(registry, gone);
    RegisterGraph(registry, "Gate");
    const GUID changed[] = {gate, door, unused};
    for (int batch = 0; batch < 2; ++batch)
    {
        assets.FilesChanged.Invoke(changed);
        scene.PreUiActions.FlushOnce();
    }

    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, " is gone"), 2u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Gate.graph' is gone, and another file has this name now. Entities "
                                                   "that use it in the open scene 'Courtyard': 2."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Door.graph' is gone. Entities that use it in the open scene "
                                                   "'Courtyard': 1."),
              1u);
}

// An ignore rule takes the record of an asset and leaves its file. The panel and the log still name the asset.
TEST(MissingAssetTrackerTests, AnAssetThatLeavesTheProjectIsNamedAlthoughItsFileStays)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID graph = RegisterGraph(assets.GetRegistry(), "Ignored");
    ScannedScene scene(assets, graph);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);

    assets.GetRegistry().UnregisterAsset(graph);
    assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
    scene.PreUiActions.FlushOnce();

    EXPECT_TRUE(scene.Tracker.IsAssetMissing(graph));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Ignored.graph' is gone."), 1u);
}

// A branch without many assets of the open scene does not fill the log with one warning for each.
TEST(MissingAssetTrackerTests, ManyAssetsThatGoAwayAreCounted)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    std::vector<GUID> gone;
    for (int i = 0; i < 8; ++i)
        gone.push_back(RegisterGraph(registry, ("Fence" + std::to_string(i)).c_str()));
    ScannedScene scene(assets, gone.front());
    for (const GUID& fence : gone)
        AddReferrer(scene.World, fence);

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    scene.Tracker.RescanActive();
    for (const GUID& fence : gone)
        RemoveFile(registry, fence);
    assets.FilesChanged.Invoke(gone);
    scene.PreUiActions.FlushOnce();

    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, ".graph' is gone"), 5u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "3 more assets of the open scene are gone"), 1u);
}

// A pull moves an asset of the open scene. It writes the asset table before the files, so the record has the new path
// first. The panel lists the asset until the file is there, and the log does not call it gone.
TEST(MissingAssetTrackerTests, AnAssetThatAPullMovesIsNotCalledGone)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID gate = RegisterGraph(registry, "PulledGate");
    ScannedScene scene(assets, gate);
    ASSERT_FALSE(scene.Tracker.IsAssetMissing(gate));
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const auto runBatch = [&]
    {
        assets.FilesChanged.Invoke(std::span<const GUID>(&gate, 1));
        scene.PreUiActions.FlushOnce();
    };

    AssetMetadata record;
    ASSERT_TRUE(registry.TryGetAssetMetadata(gate, record));
    const std::filesystem::path before = record.Path;
    record.Path = before.parent_path() / "moved" / before.filename();
    ASSERT_TRUE(registry.RegisterAssetMetadata(record));
    runBatch();
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(gate)) << "the panel does not list the asset";

    std::filesystem::create_directories(record.Path.OnDisk().parent_path());
    std::filesystem::rename(before, record.Path);
    runBatch();
    EXPECT_FALSE(scene.Tracker.IsAssetMissing(gate)) << "the file is there";
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, " is gone"), 0u);
}

// A program writes a file and deletes it, and the notice of the write comes when the file is gone. The panel lists the
// asset at once, and the log calls it gone when its record goes.
TEST(MissingAssetTrackerTests, AnAssetWhoseRecordGoesAfterItsFileIsNamedOnce)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID gate = RegisterGraph(registry, "WrittenGate");
    const GUID other = RegisterGraph(registry, "OtherGate");
    ScannedScene scene(assets, gate);
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const auto runBatch = [&](const GUID& changed)
    {
        assets.FilesChanged.Invoke(std::span<const GUID>(&changed, 1));
        scene.PreUiActions.FlushOnce();
        Logger::Log::Flush();
    };

    AssetMetadata record;
    ASSERT_TRUE(registry.TryGetAssetMetadata(gate, record));
    ASSERT_TRUE(registry.RegisterAssetMetadata(record));
    ASSERT_TRUE(std::filesystem::remove(record.Path));
    runBatch(gate);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(gate)) << "the panel does not list the asset";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, " is gone"), 0u) << "the asset has a record";
    const uint32_t version = scene.Tracker.GetVersion();
    runBatch(gate);
    runBatch(other);
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "nothing came or went, and the batch walked the scene";

    registry.UnregisterAsset(gate);
    runBatch(other);
    runBatch(other);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, " is gone"), 1u);
    EXPECT_EQ(scene.Tracker.GetVersion(), version + 1);
}

// Lets the asset manager report the entries that changed. It reports them when an update finds no further change.
void ReportFoundByPath(AssetManager& assets)
{
    assets.Update();
    assets.Update();
}

// Adds a reference of `user` with an unknown GUID that a load found at the path of `found`, and lets the asset manager
// report it.
void FindByPath(AssetManager& assets, const GUID& user, const std::filesystem::path& userFile, const GUID& guid,
                const GUID& found, std::uint32_t places = 0)
{
    assets.GetReferencesFoundByPath().Add(
        {.User = user, .UserFile = userFile, .Guid = guid, .Path = {}, .Found = found, .Places = places});
    ReportFoundByPath(assets);
}

// The start of a project makes a record for each row of the asset table, also when the file of the row is gone. The
// file comes back with a notice of the watcher, or without one, as on a drive that was away for a moment. Then a new
// scan of the scene finds it.
TEST(MissingAssetTrackerTests, AnAssetThatIsGoneAtTheStartIsListedUntilItIsBack)
{
    (void)StartedEngine();
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_missing_at_start")};
    const std::filesystem::path assetsRoot = root.Path() / "Assets";
    const std::filesystem::path file = assetsRoot / "Rooms" / "Gate.graph";
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << "{}";
    const auto start = [&root](AssetManager& assets)
    {
        ASSERT_TRUE(assets.Initialize(root.Path() / "Assets", nullptr, root.Path() / "AssetDatabase.assetdb",
                                      root.Path() / ".Cache"));
        assets.WaitForStartupScan(kAssetSourceAliasProject);
    };
    GUID gate;
    {
        AssetManager before;
        ASSERT_NO_FATAL_FAILURE(start(before));
        ASSERT_TRUE(before.GetRegistry().RegisterAsset(file));
        gate = before.GetRegistry().GetAssetGUID(file);
        before.Shutdown();
    }
    for (const bool isReported : {false, true})
    {
        SCOPED_TRACE(isReported ? "with a notice" : "without a notice");
        std::filesystem::remove(file);
        AssetManager assets;
        ASSERT_NO_FATAL_FAILURE(start(assets));
        ASSERT_TRUE(assets.GetRegistry().HasAssetMetadata(gate)) << "the start made no record for the row";
        {
            ScannedScene scene(assets, gate);
            ASSERT_TRUE(scene.Tracker.IsAssetMissing(gate)) << "the panel does not list the asset";
            EXPECT_EQ(scene.Tracker.GetMissing().front().Path(),
                      PathToNativeUtf8(std::filesystem::path("Rooms") / "Gate.graph"));
            EXPECT_EQ(TilesOf(scene.Tracker, assetsRoot, file.parent_path()).LostAssets,
                      std::vector<std::string>{"Gate.graph"});
            FindByPath(assets, GUID::Generate(), {}, GUID::Generate(), gate);
            EXPECT_TRUE(scene.Tracker.GetShownByPath().empty()) << "a missing file is shown nowhere";

            std::ofstream(file, std::ios::binary) << "{}";
            if (isReported)
            {
                assets.ExpectWrite(file).Report(file);
                assets.FilesChanged.Invoke(std::span<const GUID>(&gate, 1));
                scene.PreUiActions.FlushOnce();
            }
            else
                scene.Tracker.RescanActive();
            EXPECT_FALSE(scene.Tracker.IsAssetMissing(gate)) << "the file is back";
            EXPECT_EQ(scene.Tracker.GetShownByPath().size(), 1u) << "the file is back and is found by its path";
        }
        assets.Shutdown();
    }
}

// The project does not know the GUID of a reference, so the file at its path is used. The panel lists it below the
// missing assets, and the log has one line for it in a session: the scene can be read many times.
TEST(MissingAssetTrackerTests, AnAssetThatIsFoundByItsPathHasOneLineAndARow)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID rock = RegisterGraph(assets.GetRegistry(), "FoundRock");
    ScannedScene scene(assets, rock);
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const std::filesystem::path yard = assets.GetRegistry().GetAssetRoot() / "Scenes" / "FoundYard.scene";
    const GUID scenery = GUID::Generate();
    const GUID unknown = GUID::Generate();

    for (int read = 0; read < 3; ++read)
    {
        assets.GetReferencesFoundByPath().Forget(scenery);
        FindByPath(assets, scenery, yard, unknown, rock, 500);
        const std::vector<AssetShownByPath> shown = scene.Tracker.GetShownByPath();
        ASSERT_EQ(shown.size(), 1u);
        EXPECT_EQ(shown[0].UserName, PathToNativeUtf8(std::filesystem::path("Scenes") / "FoundYard.scene"));
        EXPECT_EQ(shown[0].Places, 500u);
        EXPECT_EQ(shown[0].Guid, unknown);
    }
    EXPECT_EQ(scene.Notifications, 1) << "a read with the same result builds the panel again";
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
    FindByPath(assets, scenery, yard, GUID::Generate(), rock, 2);
    EXPECT_EQ(scene.Tracker.GetShownByPath().size(), 2u);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "in 500 places only because this file is at the saved path"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "in 2 places only because this file is at the saved path"), 1u);

    RemoveFile(assets.GetRegistry(), rock);
    assets.FilesChanged.Invoke(std::span<const GUID>(&rock, 1));
    EXPECT_TRUE(scene.Tracker.GetShownByPath().empty()) << "the file is gone, so nobody shows it";
    assets.GetReferencesFoundByPath().Forget(scenery);
    ReportFoundByPath(assets);
}

// Only a scene and a prefab get the new GUID by a save. A material and an animation need another step.
TEST(MissingAssetTrackerTests, TheAdviceForAnAssetThatIsFoundByItsPathFitsItsUser)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID rock = RegisterGraph(registry, "AdvisedRock");
    ScannedScene scene(assets, rock);
    struct Case
    {
        GUID User;
        std::filesystem::path File;
        std::string Name;   // the end of it, in the letter case of the disk
        std::string Advice; // a part of it
    };
    const std::filesystem::path root = registry.GetAssetRoot();
    const std::array cases{
        Case{GUID::Generate(), root / "Advised.scene", "Advised.scene", "Then save the scene"},
        Case{GUID::Generate(), root / "Advised.prefab", "Advised.prefab", "Then save the prefab"},
        Case{GUID::Generate(), root / "Advised.anim", "Advised.anim", "in the Animation window and save it"},
        Case{RegisterFile(registry, "NewName.scene", AssetType::Scene), root / "OldName.scene", "NewName.scene",
             "Then save the scene"},
        Case{RegisterFile(registry, "Advised.material", AssetType::Material), {}, "Advised.material",
             "Open the material"},
        Case{GUID::Generate(), {}, "A material without a file of its own", "Open the material"},
        Case{GUID::Null(), {}, "The open scene", "Then save the scene"},
        Case{GUID::Generate(), root.parent_path() / "Outside" / "Shared.scene", "Shared.scene", "Then save the scene"},
    };
    for (const Case& user : cases)
    {
        SCOPED_TRACE(user.Name);
        FindByPath(assets, user.User, user.File, GUID::Generate(), rock);
        const std::vector<AssetShownByPath> shown = scene.Tracker.GetShownByPath();
        ASSERT_EQ(shown.size(), 1u);
        EXPECT_NE(shown[0].Advice.find(user.Advice), std::string::npos) << shown[0].Advice;
        EXPECT_TRUE(shown[0].UserName.ends_with(user.Name)) << shown[0].UserName;
        assets.GetReferencesFoundByPath().Forget(user.User);
        ReportFoundByPath(assets);
        EXPECT_TRUE(scene.Tracker.GetShownByPath().empty());
    }
}

// The list needs disk calls for each entry, and no change of the scene changes it. So only a refresh finds that a file
// went without a notice.
TEST(MissingAssetTrackerTests, AChangeOfTheSceneDoesNotCollectTheAssetsThatAreFoundByTheirPaths)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID rock = RegisterGraph(assets.GetRegistry(), "KeptRock");
    ScannedScene scene(assets, rock);
    const GUID scenery = GUID::Generate();
    FindByPath(assets, scenery, {}, GUID::Generate(), rock);
    ASSERT_EQ(scene.Tracker.GetShownByPath().size(), 1u);
    RemoveFile(assets.GetRegistry(), rock);

    scene.World.CreateEntity();
    Editor::NotifyWorldStructure(&scene.Changes, &scene.World);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(rock)) << "the change did not scan the scene";
    EXPECT_EQ(scene.Tracker.GetShownByPath().size(), 1u) << "the change collected the list again";
    scene.Tracker.RescanActive();
    EXPECT_TRUE(scene.Tracker.GetShownByPath().empty());
    assets.GetReferencesFoundByPath().Forget(scenery);
    ReportFoundByPath(assets);
}

// A project that lost its asset table finds each asset by its path. The log names the first ones and the number of the
// others.
TEST(MissingAssetTrackerTests, ManyAssetsThatAreFoundByTheirPathsDoNotFillTheLog)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID rock = RegisterGraph(assets.GetRegistry(), "ManyRocks");
    ScannedScene scene(assets, rock);
    std::vector<std::string> lines;
    const TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const GUID scenery = GUID::Generate();
    for (int reference = 0; reference < 25; ++reference)
    {
        assets.GetReferencesFoundByPath().Add({.User = scenery, .Guid = GUID::Generate(), .Path = {}, .Found = rock});
        assets.Update();
        EXPECT_TRUE(scene.Tracker.GetShownByPath().empty()) << "a load of many frames is reported once, at its end";
    }
    assets.Update();

    EXPECT_EQ(scene.Tracker.GetShownByPath().size(), 25u);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "only because this file is at the saved path"), 20u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "5 more assets are used only because of their path"), 1u);
    assets.GetReferencesFoundByPath().Forget(scenery);
    ReportFoundByPath(assets);
}

// A game declares its components without a namespace, so one can have the exact name of a scene schema of the engine.
TEST(MissingAssetTrackerTests, AGameComponentWithTheNameOfASchemaHidesNoMissingAsset)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("GameLogicGraph");
    const GUID graph = GUID::Generate();
    const ScannedScene scene(assets, graph);

    EXPECT_TRUE(scene.Tracker.IsAssetMissing(graph));
}

// The import of a file that the scene uses takes no asset away and brings none back. The last known file stays right
// without a scan: the warning of a later delete names the file as it is after the import.
TEST(MissingAssetTrackerTests, AnImportOfAUsedAssetWalksNoScene)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID graph = RegisterGraph(registry, "Mill");
    ScannedScene scene(assets, graph);
    const uint32_t version = scene.Tracker.GetVersion();
    const auto importFile = [&] {
        assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
        scene.PreUiActions.FlushOnce();
    };

    importFile();
    RegisterGraph(registry, "Windmill", graph);
    importFile();
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "an import walked the scene";
    EXPECT_EQ(scene.Notifications, 0);

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    RemoveFile(registry, graph);
    importFile();
    Logger::Log::Flush();
    EXPECT_EQ(scene.Tracker.GetVersion(), version + 1);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Windmill.graph' is gone"), 1u);

    RegisterGraph(registry, "Windmill", graph);
    importFile();
    EXPECT_EQ(scene.Tracker.GetVersion(), version + 2) << "the asset came back";
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
}

// Another program renames a file over a second one. The registry keeps the record of the second, and the batch names
// only that one, so the loss of the first shows only in the registry.
TEST(MissingAssetTrackerTests, AUsedFileThatReplacesAnotherUsedFileIsNoticedAsGone)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID replaced = RegisterGraph(registry, "Kiln");
    const GUID renamed = RegisterGraph(registry, "KilnNew");
    ScannedScene scene(assets, replaced);
    AddReferrer(scene.World, renamed);
    scene.Tracker.RescanActive();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 0u);
    const uint32_t version = scene.Tracker.GetVersion();

    AssetMetadata from;
    AssetMetadata to;
    ASSERT_TRUE(registry.TryGetAssetMetadata(renamed, from) && registry.TryGetAssetMetadata(replaced, to));
    std::filesystem::rename(from.Path, to.Path);
    ASSERT_TRUE(registry.TryRenameAssetPath(from.Path, to.Path));
    ASSERT_TRUE(registry.HasAssetMetadata(replaced));
    assets.FilesChanged.Invoke(std::span<const GUID>(&replaced, 1));
    scene.PreUiActions.FlushOnce();
    EXPECT_EQ(scene.Tracker.GetVersion(), version + 1);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(renamed));
    EXPECT_FALSE(scene.Tracker.IsAssetMissing(replaced));
}

// A file can get a new GUID, and the registry then leads the one that the scene names to it. The batch names either one.
// The asset that was missing is there again, and a used asset that was there needs no walk.
TEST(MissingAssetTrackerTests, ANewGuidOfAUsedAssetWalksOnlyWhenTheAssetWasMissing)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    struct Round
    {
        const char* Name;
        bool WasMissing;
        bool BatchNamesTheNewGuid;
    };
    for (const auto& [name, wasMissing, batchNamesTheNewGuid] :
         {Round{"missing before, the batch names the former GUID", true, false},
          Round{"missing before, the batch names the new GUID", true, true},
          Round{"there before, the batch names the former GUID", false, false}})
    {
        SCOPED_TRACE(name);
        const GUID former = wasMissing ? GUID::Generate() : RegisterGraph(registry, "Mill");
        ScannedScene scene(assets, former);
        ASSERT_EQ(scene.Tracker.IsAssetMissing(former), wasMissing);
        const uint32_t version = scene.Tracker.GetVersion();

        registry.UnregisterAsset(former);
        const GUID current = RegisterGraph(registry, "Windmill");
        ASSERT_TRUE(registry.AddRedirect(former, current));
        assets.FilesChanged.Invoke(std::span<const GUID>(batchNamesTheNewGuid ? &current : &former, 1));
        scene.PreUiActions.FlushOnce();
        EXPECT_EQ(scene.Tracker.GetVersion(), version + (wasMissing ? 1 : 0));
        EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);

        // The list can hold the new GUID while a batch names the former one. The last known file follows it.
        RegisterGraph(registry, "Post mill", current);
        assets.FilesChanged.Invoke(std::span<const GUID>(&former, 1));
        RemoveFile(registry, current);
        assets.FilesChanged.Invoke(std::span<const GUID>(&current, 1));
        scene.PreUiActions.FlushOnce();
        ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
        EXPECT_TRUE(scene.Tracker.GetMissing().front().LastKnownPath.ends_with("Post mill.graph"));
        EXPECT_TRUE(registry.RemoveRedirect(former));
    }
}

TEST(MissingAssetTrackerTests, TwoBatchesInOneFrameRescanOnce)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID graph = RegisterGraph(assets.GetRegistry(), "Sentry");
    ScannedScene scene(assets, graph);
    const uint32_t version = scene.Tracker.GetVersion();

    RemoveFile(assets.GetRegistry(), graph);
    assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
    assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "the rescan waits for the frame's queue";
    scene.PreUiActions.FlushOnce();

    EXPECT_EQ(scene.Tracker.GetVersion(), version + 1);
    EXPECT_EQ(scene.Notifications, 1);
}

TEST(MissingAssetTrackerTests, AReferenceAddedAfterTheScanIsFoundWhenItsAssetIsDeleted)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "Watch"));

    // A reference assigned in the Inspector changes no world structure, so no rescan runs.
    const GUID assigned = RegisterGraph(assets.GetRegistry(), "Assigned");
    AddReferrer(scene.World, assigned);

    RemoveFile(assets.GetRegistry(), assigned);
    assets.FilesChanged.Invoke(std::span<const GUID>(&assigned, 1));
    scene.PreUiActions.FlushOnce();

    EXPECT_EQ(scene.Notifications, 1);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(assigned));
}

// An entity switched off or on keeps its components and so its asset references: the switch, undo
// included, walks no scene. An entity created through the editor walks it once.
TEST(MissingAssetTrackerTests, SwitchingAnEntityWalksNoSceneAndCreatingOneWalksItOnce)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "Lookout"));
    const uint32_t version = scene.Tracker.GetVersion();
    Editor::UndoRedoService undo;

    const ECS::EntityHandle switched[] = {scene.Referrer};
    Editor::CommitEntityEnabledToggle(scene.World, &undo, &scene.Changes, switched, false);
    undo.Undo();
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "a switch rescanned the scene";

    scene.World.CreateEntity();
    Editor::NotifyWorldStructure(&scene.Changes, &scene.World);
    EXPECT_EQ(scene.Tracker.GetVersion(), version + 1) << "a created entity did not rescan the scene once";
}

// Play runs on the scene's world and Stop restores that world: neither walks the scene, and the list
// stays. After Stop a reference added to the scene is found at once.
TEST(MissingAssetTrackerTests, PlayAndStopWalkNoSceneAndKeepTheList)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID deleted = GUID::Generate();
    ScannedScene scene(assets, deleted);
    ASSERT_TRUE(scene.Tracker.IsAssetMissing(deleted));
    const uint32_t version = scene.Tracker.GetVersion();
    PlaySession session(scene);

    session.PlayMode.EnterPlayMode();
    ASSERT_EQ(session.PlayMode.GetState(), Editor::PlayModeState::Play);
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "Play walked the scene";
    session.PlayMode.ExitPlayMode();
    ASSERT_EQ(session.PlayMode.GetState(), Editor::PlayModeState::Edit);
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "Stop walked the scene that it restored";
    EXPECT_EQ(scene.Notifications, 0);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(deleted));

    const GUID added = GUID::Generate();
    AddReferrer(scene.World, added);
    Editor::NotifyWorldStructure(&scene.Changes, &scene.World);
    EXPECT_EQ(scene.Tracker.GetVersion(), version + 1) << "a reference added after Stop did not rescan the scene once";
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(added));
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 2u) << "the restored scene holds the reference it had before Play";
}

// A module that arrives after the scene gives an entity a component that names a missing asset. The list shows the
// asset with no other change of the scene, after one scan, also when the load changed a prefab instance too. A load that
// applies nothing scans nothing.
TEST(MissingAssetTrackerTests, AMissingAssetNamedByAComponentOfALateModuleIsListedAfterOneScan)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "Harbor"));
    const GUID lost = GUID::Generate();
    const std::string lines = "[path=\"Graphs/Lost.graph\" guid=\"" + lost.ToString() + "\"]";
    ECS::UnresolvedComponentStore& kept = scene.World.GetUnresolvedComponents();
    kept.Add(scene.World.CreateEntity(), {"LateGraphHolder", {{"Graph", lines}}, {}});
    int structureChanges = 0;
    const auto structure = scene.Changes.SubscribeWorldStructureChanged(
        [&structureChanges](const Editor::EditorChangeNotifications::WorldStructureChangedEvent&) { ++structureChanges; });
    const uint32_t version = scene.Tracker.GetVersion();

    ASSERT_EQ(Scene::ResolveKeptComponents(scene.World), 0u) << "the type is not registered yet";
    scene.PreUiActions.FlushOnce();
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "a load that applied nothing scanned the scene";

    RegisterProbe<LateGraphHolder>("LateGraphHolder");
    ECS::World registration;
    registration.AddComponentImmediate(registration.CreateEntity(), LateGraphHolder{});
    std::vector<std::string> warnings;
    const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    ASSERT_EQ(Scene::ResolveKeptComponents(scene.World), 1u);
    EXPECT_EQ(structureChanges, 0) << "components that a load applied are no structure change";
    scene.PreUiActions.FlushOnce();
    EXPECT_EQ(scene.Tracker.GetVersion(), version + 1);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(lost));
    EXPECT_EQ(scene.Notifications, 1);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, " is gone"), 0u) << "no file went away";

    // One more entity that uses the asset changes its row, and the set of missing assets stays the same.
    kept.Add(scene.World.CreateEntity(), {"LateGraphHolder", {{"Graph", lines}}, {}});
    ASSERT_EQ(Scene::ResolveKeptComponents(scene.World), 1u);
    scene.PreUiActions.FlushOnce();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
    EXPECT_EQ(scene.Tracker.GetMissing().front().EntityCount, 2u);
    EXPECT_EQ(scene.Notifications, 2) << "the open panel shows the old number of entities";

    // The editor reports the changed instances of the same load after it: that scan is the only one.
    kept.Add(scene.World.CreateEntity(), {"LateGraphHolder", {{"Graph", lines}}, {}});
    ASSERT_EQ(Scene::ResolveKeptComponents(scene.World), 1u);
    Editor::NotifyWorldStructure(&scene.Changes, &scene.World);
    scene.PreUiActions.FlushOnce();
    EXPECT_EQ(scene.Tracker.GetVersion(), version + 3);
    scene.Changes.Unsubscribe(structure);
}

// With the managed Play hooks bound, as in the editor, the start of Play still walks no scene.
TEST(MissingAssetTrackerTests, PlayWithManagedHooksBoundWalksNoScene)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, GUID::Generate());
    const uint32_t version = scene.Tracker.GetVersion();
    PlaySession session(scene, &BoundManagedHooks);

    session.PlayMode.EnterPlayMode();
    ASSERT_EQ(session.PlayMode.GetState(), Editor::PlayModeState::Play);
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "Play walked the scene";
    session.PlayMode.ExitPlayMode();
}

// A scan that runs during Play reads the Play world, so Stop scans the scene that it restores: an asset
// deleted during Play is listed for the entity that the game destroyed and Stop brought back.
TEST(MissingAssetTrackerTests, StopScansTheRestoredSceneAfterAScanDuringPlay)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID graph = RegisterGraph(assets.GetRegistry(), "Ambush");
    ScannedScene scene(assets, graph);
    PlaySession session(scene);
    session.PlayMode.EnterPlayMode();
    ASSERT_EQ(session.PlayMode.GetState(), Editor::PlayModeState::Play);

    scene.World.DestroyEntityImmediate(scene.Referrer);
    RemoveFile(assets.GetRegistry(), graph);
    assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
    scene.PreUiActions.FlushOnce();
    EXPECT_FALSE(scene.Tracker.IsAssetMissing(graph)) << "no entity of the Play world references the deleted asset";

    session.PlayMode.ExitPlayMode();
    ASSERT_EQ(session.PlayMode.GetState(), Editor::PlayModeState::Edit);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(graph)) << "Stop brought the entity back with its reference";
    EXPECT_EQ(scene.Notifications, 1);
}

// A primitive mesh and the default material are built into the engine and have no row in the registry:
// a scene that uses them misses only the asset that is really gone.
TEST(MissingAssetTrackerTests, BuiltInPrimitiveMeshAndMaterialAreNotMissing)
{
    using Engine::Renderer::PrimitiveGenerator;
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID deleted = GUID::Generate();
    ScannedScene scene(assets, deleted);

    const ECS::EntityHandle primitive = scene.World.CreateEntity();
    scene.World.AddComponentImmediate(primitive, PrimitiveGenerator::MakePrimitiveMeshRenderer(
                                                     nullptr, PrimitiveGenerator::CubeGuid(),
                                                     PrimitiveGenerator::DefaultMaterialGuid()));
    scene.Tracker.RescanActive();

    EXPECT_FALSE(scene.Tracker.IsAssetMissing(PrimitiveGenerator::CubeGuid()));
    EXPECT_FALSE(scene.Tracker.IsAssetMissing(PrimitiveGenerator::DefaultMaterialGuid()));
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(deleted));
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 1u);

    const uint32_t version = scene.Tracker.GetVersion();
    const GUID unrelated = RegisterGraph(assets.GetRegistry(), "Beacon");
    assets.FilesChanged.Invoke(std::span<const GUID>(&unrelated, 1));
    scene.PreUiActions.FlushOnce();
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "a built-in counted as an asset that lost its record";
}

// An asset removed from a folder of four Hebrew letters and a CJK letter is listed with its last known path below
// the asset root. No single-byte Windows code page holds these letters together, so a conversion through the code
// page throws. This test is red only on a machine whose code page is not UTF-8.
TEST(MissingAssetTrackerTests, ARemovedAssetInAFolderOutsideTheCodePageKeepsItsRelativeLastKnownPath)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_missing_codepage")};
    const std::filesystem::path relative =
        PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93\xE4\xB8\xAD") / "orphan.material";
    AssetManager assets;
    MountProjectThatKeepsRemovedAssets(assets, root.Path());
    const GUID removed = RegisterAndRemoveMaterial(assets, relative);

    std::unique_ptr<ScannedScene> scene;
    EXPECT_NO_THROW(scene = std::make_unique<ScannedScene>(assets, removed));
    ASSERT_NE(scene, nullptr);
    const std::vector<MissingAssetEntry> missing = scene->Tracker.GetMissing();
    ASSERT_EQ(missing.size(), 1u);
    EXPECT_EQ(missing.front().LastKnownPath, PathToNativeUtf8(relative));
    scene.reset();
    assets.Shutdown();
}

// A scan of 200 entities of one archetype asks a schema for its component type no more often than a scan of one entity.
TEST(MissingAssetTrackerTests, AScanReadsTheSchemasOnceForAnArchetype)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const TestUtils::ScopedGameModule game;
    game.AddSchema(std::make_unique<WalkProbeSchema>());
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "walk_referenced"));
    const GUID missing = GUID::Generate();
    const auto addProbe = [&] {
        scene.World.AddComponentImmediate(scene.World.CreateEntity(), WalkProbe{.Asset = missing});
    };
    const auto typeReadsOfAScan = [&] {
        WalkProbeSchema::s_TypeReads = 0;
        scene.Tracker.RescanActive();
        return WalkProbeSchema::s_TypeReads;
    };

    addProbe();
    const int readsForOne = typeReadsOfAScan();
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(missing)) << "the scan did not reach the probe";
    for (int i = 0; i < 199; ++i)
        addProbe();
    EXPECT_LE(typeReadsOfAScan(), readsForOne);
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u) << "200 references to one missing asset are one row";
    EXPECT_EQ(scene.Tracker.GetMissing().front().EntityCount, 200u);
}

TEST(MissingAssetTrackerTests, AScanAfterAChangeReadsOnlyTheChunksThatChanged)
{
    constexpr int kProbes = 8000; // more than ten chunks
    AssetManager& assets = StartedEngine().GetAssetManager();
    const TestUtils::ScopedGameModule game;
    game.AddSchema(std::make_unique<WalkProbeSchema>());
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "chunk_referenced"));
    const GUID there = RegisterGraph(assets.GetRegistry(), "chunk_probed");
    std::vector<ECS::EntityHandle> probes;
    for (int i = 0; i < kProbes; ++i)
    {
        probes.push_back(scene.World.CreateEntity());
        scene.World.AddComponentImmediate(probes.back(), WalkProbe{.Asset = there});
    }
    EXPECT_EQ(ProbeReadsOfAScan(scene), kProbes);
    EXPECT_EQ(ProbeReadsOfAScan(scene), 0) << "nothing changed";

    const GUID missing = GUID::Generate();
    scene.World.AddComponentImmediate(probes[10], WalkProbe{.Asset = missing});
    const int readsAfterAnEdit = ProbeReadsOfAScan(scene);
    EXPECT_GT(readsAfterAnEdit, 0);
    EXPECT_LT(readsAfterAnEdit, kProbes / 4);
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
    EXPECT_EQ(scene.Tracker.GetMissing().front().EntityCount, 1u);

    // The last entity of the table takes the place of a destroyed one.
    scene.World.DestroyEntityImmediate(probes[10]);
    EXPECT_LT(ProbeReadsOfAScan(scene), kProbes / 4);
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
}

// A removal fills the hole with the last entity of the table, so the last chunk loses an entity with no write to it.
TEST(MissingAssetTrackerTests, AnAssetGoesWithItsLastUserFromTheLastChunk)
{
    constexpr int kProbes = 2000; // more than one chunk
    AssetManager& assets = StartedEngine().GetAssetManager();
    const TestUtils::ScopedGameModule game;
    game.AddSchema(std::make_unique<WalkProbeSchema>());
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "last_referenced"));
    const GUID there = RegisterGraph(assets.GetRegistry(), "last_probed");
    const GUID missing = GUID::Generate();
    const auto addProbe = [&scene](const GUID& graph) {
        const ECS::EntityHandle probe = scene.World.CreateEntity();
        scene.World.AddComponentImmediate(probe, WalkProbe{.Asset = graph});
        return probe;
    };
    std::vector<ECS::EntityHandle> probes;
    for (int i = 0; i < kProbes; ++i)
        probes.push_back(addProbe(there));
    const ECS::EntityHandle user = addProbe(missing);
    SceneAssetReader reader;
    const auto scan = [&] {
        scene.Tracker.RescanActive();
        reader.Read(scene.World, assets.GetRegistry());
    };
    scan();
    ASSERT_GT(reader.GetAssets().at(there), 1u) << "the probes fill one chunk only";

    scene.World.DestroyEntityImmediate(probes[10]);
    scan();
    EXPECT_EQ(reader.GetAssets().at(missing), 1u) << "the chunk that the user left still names the asset";
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 1u);

    scene.World.DestroyEntityImmediate(user);
    scan();
    EXPECT_FALSE(reader.GetAssets().contains(missing)) << "no entity names the asset";
    EXPECT_EQ(reader.GetReferenceCount(), static_cast<std::size_t>(kProbes)) << "the probes and the first referrer";
    ASSERT_FALSE(scene.Tracker.IsAssetMissing(missing));
    const uint32_t version = scene.Tracker.GetVersion();
    assets.FilesChanged.Invoke(std::span<const GUID>(&there, 1));
    scene.PreUiActions.FlushOnce();
    EXPECT_EQ(scene.Tracker.GetVersion(), version) << "the import of an asset that is there scanned the scene";
}

// The tracker does not follow a component that the schema does not name, so the list can be old. But it has no asset
// without an entity.
TEST(MissingAssetTrackerTests, ASchemaThatReadsAnotherComponentListsNoAssetWithoutAUser)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const TestUtils::ScopedGameModule game;
    game.AddSchema(std::make_unique<TwoComponentProbeSchema>());
    const GUID there = RegisterGraph(assets.GetRegistry(), "Sluice");
    ScannedScene scene(assets, there);
    const GUID missing = GUID::Generate();
    const ECS::EntityHandle probe = scene.World.CreateEntity();
    scene.World.AddComponentImmediate(probe, ReflectedCounter{});
    scene.World.AddComponentImmediate(probe, WalkProbe{.Asset = missing});
    scene.Tracker.RescanActive();
    ASSERT_TRUE(scene.Tracker.IsAssetMissing(missing));

    scene.World.GetComponentForWrite<ReflectedCounter>(probe)->Count = 1;
    scene.Tracker.RescanActive();
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
    ASSERT_FALSE(scene.Tracker.IsAssetMissing(missing)) << "the asset has no row";
    assets.FilesChanged.Invoke(std::span<const GUID>(&there, 1));
    scene.PreUiActions.FlushOnce();
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
}

// No component changes when a file goes away or comes back, so only the registry can tell.
TEST(MissingAssetTrackerTests, AnAssetThatGoesAwayOrLandsIsNoticedWithNoChangeOfTheScene)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID graph = RegisterGraph(registry, "Quarry");
    ScannedScene scene(assets, graph);
    const auto importFile = [&] {
        const uint32_t version = scene.Tracker.GetVersion();
        assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
        scene.PreUiActions.FlushOnce();
        return scene.Tracker.GetVersion() - version;
    };

    registry.UnregisterAsset(graph);
    EXPECT_EQ(importFile(), 1u) << "scans";
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(graph));

    RegisterGraph(registry, "Quarry", graph);
    EXPECT_EQ(importFile(), 1u) << "scans";
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);

    EXPECT_EQ(importFile(), 0u) << "the import of a used asset that is there";
    registry.UnregisterAsset(graph);
    scene.Tracker.RescanActive();
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(graph)) << "a scan with no batch of files";
}

// A record can be there before its file, so the registry asks the disk. No change count moves when the file lands.
TEST(MissingAssetTrackerTests, AFileThatLandsAfterItsRecordIsNoticedWithNoOtherChange)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID graph = RegisterGraph(registry, "Weir");
    AssetMetadata record;
    ASSERT_TRUE(registry.TryGetAssetMetadata(graph, record));
    RemoveFile(registry, graph);
    ASSERT_TRUE(registry.RegisterAssetMetadata(record));
    ScannedScene scene(assets, graph);
    ASSERT_TRUE(scene.Tracker.IsAssetMissing(graph));
    const std::uint64_t changes = registry.GetMetaValueChangeCount();

    std::ofstream(record.Path.OnDisk(), std::ios::binary) << "{}";
    scene.Tracker.RescanActive();
    ASSERT_EQ(registry.GetMetaValueChangeCount(), changes) << "the scan had another reason to read the scene";
    EXPECT_FALSE(scene.Tracker.IsAssetMissing(graph));
}

// An Animator holds the GUID that its model had when the user picked it, and its schema asks the registry for the
// present one. So a rename changes what the component names, with no write to it.
TEST(MissingAssetTrackerTests, ARenamedModelThatGoesAwayIsMissingForItsAnimator)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID model = RegisterFile(registry, "Walker.glb", AssetType::Model);
    ScannedScene scene(assets, RegisterGraph(registry, "animator_referenced"));
    const ECS::EntityHandle entity = scene.World.CreateEntity();
    Components::Animator animator{};
    animator.SelectEmbeddedClip(model, 0);
    scene.World.AddComponentImmediate(entity, animator);
    scene.Tracker.RescanActive();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 0u);
    const auto fileChanges = [&] {
        assets.FilesChanged.Invoke(std::span<const GUID>(&model, 1));
        scene.PreUiActions.FlushOnce();
    };

    AssetMetadata record;
    ASSERT_TRUE(registry.TryGetAssetMetadata(model, record));
    const std::filesystem::path moved = record.Path.OnDisk().parent_path() / "Strider.glb";
    std::filesystem::rename(record.Path, moved);
    ASSERT_TRUE(registry.TryRenameAssetPath(record.Path, moved));
    fileChanges();
    const GUID renamed = registry.ResolveGuid(model);
    ASSERT_NE(renamed, model) << "the rename gave the asset no new GUID";
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 0u);

    RemoveFile(registry, model);
    fileChanges();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
    const MissingAssetEntry entry = scene.Tracker.GetMissing().front();
    EXPECT_EQ(entry.Guid, renamed);
    EXPECT_EQ(entry.ComponentName, "Animator");
    // The asset table has the row of a renamed asset under its former GUID, so the path is the registry's.
    EXPECT_TRUE(entry.LastKnownPath.ends_with("Strider.glb")) << entry.LastKnownPath;
    EXPECT_EQ(scene.Tracker.ClearAllReferencesToActive(renamed), 1u);
    EXPECT_TRUE(scene.World.GetComponent<Components::Animator>(entity)->clipSourceModelGuid.IsNull());
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
    EXPECT_TRUE(registry.RemoveRedirect(model));
}

// A redirect can come with no change of a record, as when a second program saved a rename.
TEST(MissingAssetTrackerTests, ARedirectAloneChangesWhatAnAnimatorNames)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    ScannedScene scene(assets, RegisterGraph(registry, "redirect_referenced"));
    const GUID former = GUID::Generate();
    Components::Animator animator{};
    animator.SelectEmbeddedClip(former, 0);
    scene.World.AddComponentImmediate(scene.World.CreateEntity(), animator);
    scene.Tracker.RescanActive();
    ASSERT_TRUE(scene.Tracker.IsAssetMissing(former));

    const GUID current = GUID::Generate();
    ASSERT_TRUE(registry.AddRedirect(former, current));
    scene.Tracker.RescanActive();
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 1u);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(current));

    ASSERT_TRUE(registry.RemoveRedirect(former));
    scene.Tracker.RescanActive();
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 1u);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(former));
}

// An Animator can hold the GUID of its clip alone. The clip in memory then names the file of the model, and the
// registry has the asset of this file.
TEST(MissingAssetTrackerTests, AClipThatLoadsTellsWhichModelItsAnimatorUses)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID model = RegisterFile(registry, "Runner.glb", AssetType::Model);
    AssetMetadata record;
    ASSERT_TRUE(registry.TryGetAssetMetadata(model, record));
    const GUID clip = ModelAsset::DeriveEmbeddedClipGuid(model, 0);
    ScannedScene scene(assets, RegisterGraph(registry, "clip_referenced"));
    Components::Animator animator{};
    animator.SelectClip(clip);
    scene.World.AddComponentImmediate(scene.World.CreateEntity(), animator);
    SceneAssetReader reader;
    const auto names = [&](const GUID& asset) {
        reader.Read(scene.World, registry);
        return reader.GetAssets().contains(asset);
    };
    EXPECT_TRUE(names(clip)) << "no clip is in memory";
    scene.Tracker.RescanActive();

    auto loaded = MakeShared<AnimationClip>(clip, record.Path);
    loaded->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(record.Path)), 0);
    ASSERT_NE(Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip, loaded), 0u);
    EXPECT_TRUE(names(model));
    scene.Tracker.RescanActive();
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);

    RemoveFile(registry, model);
    EXPECT_TRUE(names(clip)) << "no asset has the file any more";
    scene.Tracker.RescanActive();
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 1u) << "the Animator lost its model, and the list does not show it";
}

// A save asks a schema also for an entity that has only another component that the schema names, so a scan does too.
TEST(MissingAssetTrackerTests, ASchemaWithAnotherSourceIsReadWhenThatComponentChanges)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const TestUtils::ScopedGameModule game;
    game.AddSchema(std::make_unique<OtherSourceProbeSchema>());
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "other_source_referenced"));
    const GUID missing = GUID::Generate();
    const ECS::EntityHandle probe = scene.World.CreateEntity();
    scene.World.AddComponentImmediate(probe, WalkProbe{.Asset = missing});
    scene.Tracker.RescanActive();
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(missing));

    const GUID other = GUID::Generate();
    scene.World.GetComponentForWrite<WalkProbe>(probe)->Asset = other;
    scene.Tracker.RescanActive();
    EXPECT_FALSE(scene.Tracker.IsAssetMissing(missing));
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(other));
}

TEST(MissingAssetTrackerTests, AScanOfAnotherOrAClearedWorldKeepsNothing)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, GUID::Generate());
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);

    ECS::World other;
    const GUID missing = GUID::Generate();
    AddReferrer(other, missing);
    scene.Context.World = &other;
    scene.Tracker.RescanActive();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(missing));

    other.Clear();
    scene.Tracker.RescanActive();
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
    scene.Context.World = &scene.World;
}

// An archetype of the next world can get the address of one of the world before it, with as many entities and the
// same stamps. Only the id of the world tells them apart.
TEST(MissingAssetTrackerTests, AWorldInTheMemoryOfAnEarlierOneIsReadAnew)
{
    constexpr int kMostWorlds = 512;
    ScannedScene scene(StartedEngine().GetAssetManager(), GUID::Generate());
    std::vector<const ECS::Archetype*> before; // of the world before: the search keeps the parts of no older one
    bool hasReturned = false;
    for (int opened = 0; opened < kMostWorlds && !hasReturned; ++opened)
    {
        ECS::World next;
        const GUID missing = GUID::Generate();
        AddReferrer(next, missing);
        std::vector<const ECS::Archetype*> parts;
        for (const ECS::Archetype* archetype : next.GetAllArchetypes())
            if (archetype->GetEntityCount() != 0u)
                parts.push_back(archetype);
        hasReturned = std::ranges::find_first_of(parts, before) != parts.end();
        before = std::move(parts);
        scene.Context.World = &next;
        scene.Tracker.RescanActive();
        EXPECT_TRUE(scene.Tracker.IsAssetMissing(missing)) << "world " << opened;
        scene.Context.World = &scene.World;
    }
    if (!hasReturned)
        GTEST_SKIP() << "no archetype got the address of one of the world before, so this run shows nothing";
}

// A module that is built again can give a component an asset field, and the entities keep their bytes.
TEST(MissingAssetTrackerTests, AFieldTableThatAModuleReplacesIsReadAgain)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "table_referenced"));
    ECS::ComponentFieldRegistry::Register(ECS::GetComponentTypeId<ReflectedGraphHolder>(), {},
                                          ECS::ComponentTypeName<ReflectedGraphHolder>());
    const GUID missing = GUID::Generate();
    scene.World.AddComponentImmediate(scene.World.CreateEntity(),
                                      ReflectedGraphHolder{Components::AssetRef<AssetType::Graph>(missing)});
    scene.Tracker.RescanActive();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 0u);

    RegisterFields<ReflectedGraphHolder>();
    scene.Tracker.RescanActive();
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(missing));
}

// After each of many changes, the scan that reads only the changed chunks finds the assets of a first scan and lists
// its rows.
TEST(MissingAssetTrackerTests, AScanAfterAnyChangeEqualsAFirstScan)
{
    constexpr int kSteps = 400;
    AssetManager& assets = StartedEngine().GetAssetManager();
    const TestUtils::ScopedGameModule game;
    game.AddSchema(std::make_unique<WalkProbeSchema>());
    RegisterFields<ReflectedGraphHolder>();
    const std::vector<GUID> graphs = {RegisterGraph(assets.GetRegistry(), "random_there"), GUID::Generate(),
                                      GUID::Generate(), GUID::Generate(), GUID::Null()};
    ScannedScene scene(assets, graphs[1]);
    std::vector<ECS::EntityHandle> entities;
    std::mt19937 random(1224);
    const auto pick = [&random](std::size_t count) { return std::uniform_int_distribution<std::size_t>(0, count - 1)(random); };
    for (int i = 0; i < 1500; ++i)
        entities.push_back(AddReferrer(scene.World, graphs[0]));
    SceneAssetReader reader;
    reader.Read(scene.World, assets.GetRegistry());

    for (int step = 0; step < kSteps; ++step)
    {
        const std::size_t place = pick(entities.size());
        const ECS::EntityHandle entity = entities[place];
        const GUID& graph = graphs[pick(graphs.size())];
        switch (pick(7))
        {
        case 0:
            entities.push_back(AddReferrer(scene.World, graph));
            break;
        case 1:
            scene.World.DestroyEntityImmediate(entity);
            entities.erase(entities.begin() + static_cast<std::ptrdiff_t>(place));
            break;
        case 2:
            scene.World.AddComponentImmediate(entity, WalkProbe{.Asset = graph, .IsSaved = pick(4) != 0});
            break;
        case 3:
            scene.World.AddComponentImmediate(entity, ReflectedGraphHolder{Components::AssetRef<AssetType::Graph>(graph)});
            break;
        case 4:
            scene.World.AddComponentImmediate(entity, Components::PrefabInstance{graph});
            break;
        case 5:
            scene.World.AddComponentImmediate(entity, InstanceOfScene(graph));
            break;
        default:
            scene.World.RemoveComponentImmediate<WalkProbe>(entity);
            break;
        }
        scene.Tracker.RescanActive();

        DeferredActionQueue actions;
        MissingAssetTracker first;
        first.Bind(&scene.Context, &actions);
        first.RescanActive();
        ASSERT_EQ(RowsOf(scene.Tracker), RowsOf(first)) << "step " << step;

        // An asset that no entity names any more makes no row, so the rows do not show that the reader kept it.
        reader.Read(scene.World, assets.GetRegistry());
        SceneAssetReader firstReader;
        firstReader.Read(scene.World, assets.GetRegistry());
        ASSERT_EQ(reader.GetReferenceCount(), firstReader.GetReferenceCount()) << "step " << step;
        ASSERT_TRUE(reader.GetAssets() == firstReader.GetAssets()) << "step " << step;
    }
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 3u) << "the steps left too few missing assets to compare";
}

// The registry answers once for an asset, and a component without an asset field is not read: 199 more entities that
// name the same graph add no allocation to a scan.
TEST(MissingAssetTrackerTests, MoreEntitiesThatNameOneAssetAddNoAllocation)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID graph = RegisterGraph(assets.GetRegistry(), "allocation_referenced");
    RegisterFields<ReflectedCounter>();
    ScannedScene scene(assets, graph);
    const auto addEntity = [&] { scene.World.AddComponentImmediate(AddReferrer(scene.World, graph), ReflectedCounter{}); };

    addEntity();
    const std::uint64_t forOne = AllocationsOfAScan(scene);
    for (int i = 0; i < 199; ++i)
        addEntity();
    EXPECT_EQ(AllocationsOfAScan(scene), forOne);
}

TEST(MissingAssetTrackerTests, AMissingAssetInAReflectedComponentIsFound)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "reflected_referenced"));
    RegisterFields<ReflectedGraphHolder>();
    const GUID missing = GUID::Generate();
    scene.World.AddComponentImmediate(scene.World.CreateEntity(),
                                      ReflectedGraphHolder{Components::AssetRef<AssetType::Graph>(missing)});

    scene.Tracker.RescanActive();

    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
    EXPECT_EQ(scene.Tracker.GetMissing().front().Guid, missing);
    EXPECT_EQ(scene.Tracker.GetMissing().front().ComponentName, "ReflectedGraphHolder");
    EXPECT_EQ(scene.Tracker.GetMissing().front().PropertyName, "Graph");
}

// The parts of a fence name their models inside a struct array.
TEST(MissingAssetTrackerTests, AMissingModelOfAFencePartIsFoundAndCleared)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "fence_referenced"));
    const GUID missing = GUID::Generate();
    Components::SplineFence fence{};
    fence.Parts[0].Mesh = Components::ModelRef(missing);
    fence.Parts[3] = {Components::ModelRef(missing), Components::SplineFencePartKind::Post};
    const ECS::EntityHandle entity = scene.World.CreateEntity();
    scene.World.AddComponentImmediate(entity, fence);

    scene.Tracker.RescanActive();

    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
    const MissingAssetEntry entry = scene.Tracker.GetMissing().front();
    EXPECT_EQ(entry.Guid, missing);
    EXPECT_EQ(entry.Type, AssetType::Model);
    EXPECT_EQ(entry.ComponentName, "SplineFence");
    EXPECT_EQ(entry.PropertyName, "Parts0.Mesh");
    EXPECT_EQ(entry.EntityCount, 1u);

    EXPECT_EQ(scene.Tracker.ClearAllReferencesToActive(missing), 2u);
    const auto* cleared = scene.World.GetComponent<Components::SplineFence>(entity);
    EXPECT_TRUE(cleared->Parts[0].Mesh.IsNull());
    EXPECT_TRUE(cleared->Parts[3].Mesh.IsNull());
    EXPECT_EQ(cleared->Parts[3].Kind, Components::SplineFencePartKind::Post);
}

// A write in place moves no entity, so only the version of the component's column tells the next scan. The schema of
// this component is a hand-written one.
TEST(MissingAssetTrackerTests, ATextureWrittenIntoAScannedComponentIsFoundAndCleared)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "bloom_referenced"));
    const ECS::EntityHandle volume = scene.World.CreateEntity();
    scene.World.AddComponentImmediate(volume, Components::BloomEffect{});
    scene.Tracker.RescanActive();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 0u);

    const GUID missing = GUID::Generate();
    scene.World.GetComponentForWrite<Components::BloomEffect>(volume)->LensDirtTexture = Components::TextureRef(missing);
    scene.Tracker.RescanActive();

    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
    EXPECT_EQ(scene.Tracker.GetMissing().front().Guid, missing);
    EXPECT_EQ(scene.Tracker.GetMissing().front().ComponentName, "BloomEffect");
    EXPECT_EQ(scene.Tracker.ClearAllReferencesToActive(missing), 1u);
    EXPECT_TRUE(scene.World.GetComponent<Components::BloomEffect>(volume)->LensDirtTexture.IsNull());
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
}

// As above for the prefab and the scene that an entity is an instance of. No schema owns their columns.
TEST(MissingAssetTrackerTests, ASourceWrittenIntoAScannedInstanceIsFound)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID there = RegisterGraph(assets.GetRegistry(), "instance_referenced");
    ScannedScene scene(assets, there);
    scene.World.AddComponentImmediate(scene.Referrer, Components::PrefabInstance{there});
    const ECS::EntityHandle yard = AddReferrer(scene.World, there);
    scene.World.AddComponentImmediate(yard, InstanceOfScene(there));
    scene.Tracker.RescanActive();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 0u);

    const GUID prefab = GUID::Generate();
    const GUID subscene = GUID::Generate();
    scene.World.GetComponentForWrite<Components::PrefabInstance>(scene.Referrer)->Source = prefab;
    *scene.World.GetComponentForWrite<Components::SceneSubsceneInstance>(yard) = InstanceOfScene(subscene);
    scene.Tracker.RescanActive();

    EXPECT_TRUE(scene.Tracker.IsAssetMissing(prefab));
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(subscene));
}

// A scene can name one asset by its GUID and by a GUID that redirects to it.
TEST(MissingAssetTrackerTests, AMissingAssetThatTwoGuidsNameIsOneRow)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID missing = GUID::Generate();
    const GUID former = GUID::Generate();
    ASSERT_TRUE(assets.GetRegistry().AddRedirect(former, missing));
    ScannedScene scene(assets, missing);
    AddReferrer(scene.World, former);

    scene.Tracker.RescanActive();

    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
    EXPECT_EQ(scene.Tracker.GetMissing().front().EntityCount, 2u);
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(missing));
    ASSERT_TRUE(assets.GetRegistry().RemoveRedirect(former));
}

// No field of a component names the prefab or the scene that an entity is an instance of. Each is listed when its file
// is gone, also when the asset table still has its row.
TEST(MissingAssetTrackerTests, APrefabAndASceneWhoseInstancesTheSceneHoldsAreListed)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const std::array<GUID, 2> files = {RegisterFile(registry, "Crate.prefab", AssetType::Prefab),
                                       RegisterFile(registry, "Yard.scene", AssetType::Scene)};
    const auto& [crate, yard] = files;
    ScannedScene scene(assets, GUID::Null());
    scene.World.AddComponentImmediate(scene.World.CreateEntity(), Components::PrefabInstance{crate});
    scene.World.AddComponentImmediate(scene.World.CreateEntity(), InstanceOfScene(yard));
    scene.Tracker.RescanActive();
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 0u);

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    AssetMetadata crateRow;
    ASSERT_TRUE(registry.TryGetAssetMetadata(crate, crateRow));
    // A new record asks the disk for its file again. So the crate has a record and no file, as after a start.
    crateRow.Path = crateRow.Path.OnDisk().parent_path() / "Crate.prefab";
    ASSERT_TRUE(registry.RegisterAssetMetadata(crateRow));
    ASSERT_TRUE(std::filesystem::remove(crateRow.Path));
    RemoveFile(registry, yard);
    assets.FilesChanged.Invoke(files);
    scene.PreUiActions.FlushOnce();

    const std::vector<MissingAssetEntry> entries = scene.Tracker.GetMissing();
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].ComponentName, "Prefab");
    EXPECT_TRUE(entries[0].Guid == crate && entries[0].HasRecord && entries[0].Path().ends_with("Crate.prefab"));
    EXPECT_EQ(entries[1].ComponentName, "Scene");
    EXPECT_TRUE(entries[1].Guid == yard && !entries[1].HasRecord && entries[1].Path().ends_with("Yard.scene"));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Yard.scene' is gone"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Restore the file, or delete these entities."), 1u);
    EXPECT_EQ(scene.Tracker.ClearAllReferencesToActive(yard), 0u) << "an instance has no field to clear";
}

// An instance whose prefab was gone when the scene opened names the file as the scene does.
TEST(MissingAssetTrackerTests, APrefabThatTheSceneOpenedWithoutIsListed)
{
    ScannedScene scene(StartedEngine().GetAssetManager(), GUID::Null());
    const GUID crate = GUID::Generate();
    Components::SceneLostPrefab lost;
    lost.SourceGuid = Memory::ProcessLifetimeText(crate.ToString());
    lost.SourcePath = Memory::ProcessLifetimeText("Props/Crate.prefab");
    scene.World.AddComponentImmediate(scene.World.CreateEntity(), lost);
    scene.Tracker.RescanActive();

    const std::vector<MissingAssetEntry> entries = scene.Tracker.GetMissing();
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].ComponentName, "Prefab");
    EXPECT_EQ(entries[0].Guid, crate);
    EXPECT_TRUE(entries[0].Path().ends_with("Props/Crate.prefab")) << entries[0].Path();
}

// An entity that gets a component is walked at another place than before. The rows of the panel keep their order, and
// the row of an asset that two entities use still names the same one.
TEST(MissingAssetTrackerTests, AComponentThatAnEntityGetsMovesNoRow)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID gate = GUID::Generate();
    const GUID wall = GUID::Generate();
    ScannedScene scene(assets, gate);
    scene.World.AddComponentImmediate(AddReferrer(scene.World, wall), Components::MakeName("Garden Wall"));
    scene.World.AddComponentImmediate(scene.Referrer, Components::MakeName("North Gate"));
    scene.World.AddComponentImmediate(AddReferrer(scene.World, gate), Components::MakeName("South Gate"));
    ECS::UnresolvedComponentStore& paths = scene.World.GetUnresolvedComponents();
    paths.NoteUnresolvedReference(gate.ToString(), "Graphs/Gate.graph");
    paths.NoteUnresolvedReference(wall.ToString(), "Graphs/Wall.graph");
    RegisterFields<ReflectedCounter>();
    const auto rows = [&scene]
    {
        std::vector<std::string> shown;
        scene.Tracker.RescanActive();
        for (const MissingAssetEntry& entry : scene.Tracker.GetMissing())
            shown.push_back(entry.LastKnownPath + " " + entry.EntityName);
        return shown;
    };
    const std::vector<std::string> expected = {"Graphs/Gate.graph North Gate", "Graphs/Wall.graph Garden Wall"};
    EXPECT_EQ(rows(), expected);

    scene.World.AddComponentImmediate(scene.Referrer, ReflectedCounter{});

    EXPECT_EQ(rows(), expected);
}

// A row names its entity as the Hierarchy does. After a rename it shows the new name in the next frame, and a frame with
// many renames scans once.
TEST(MissingAssetTrackerTests, ARowNamesTheEntityAsTheHierarchyDoes)
{
    ScannedScene scene(StartedEngine().GetAssetManager(), GUID::Generate());
    const auto shownName = [&scene] { return scene.Tracker.GetMissing().at(0).EntityName; };
    EXPECT_EQ(shownName(), Editor::EntityIdLabel(scene.Referrer));
    const auto notify = [&scene](Editor::EditorChangeNotifications::ChangeKind kind) {
        scene.Changes.NotifyComponentChanged(
            {&scene.World, scene.Referrer, ECS::GetComponentTypeId<Components::Name>(), kind});
    };

    scene.World.AddComponentImmediate(scene.Referrer, Components::MakeName("North Gate"));
    notify(Editor::EditorChangeNotifications::ChangeKind::Preview);
    EXPECT_TRUE(scene.PreUiActions.Empty()) << "each typed letter would walk the scene";
    notify(Editor::EditorChangeNotifications::ChangeKind::Commit);
    notify(Editor::EditorChangeNotifications::ChangeKind::Commit);
    scene.PreUiActions.FlushOnce();

    EXPECT_EQ(shownName(), "North Gate");
    EXPECT_EQ(scene.Notifications, 1);
}

TEST(MissingAssetTrackerTests, ClearingAMissingAssetClearsItInEachComponentAndLeavesTheOthers)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    RegisterFields<ReflectedGraphHolder>();
    const GUID missing = GUID::Generate();
    const GUID otherMissing = GUID::Generate();
    ScannedScene scene(assets, missing);
    const ECS::EntityHandle second = AddReferrer(scene.World, missing);
    scene.World.AddComponentImmediate(second, ReflectedGraphHolder{Components::AssetRef<AssetType::Graph>(missing)});
    const ECS::EntityHandle other = AddReferrer(scene.World, otherMissing);
    scene.Tracker.RescanActive();
    const std::vector<MissingAssetEntry> entries = scene.Tracker.GetMissing();
    ASSERT_EQ(entries.size(), 2u);
    const auto entry = std::ranges::find(entries, missing, &MissingAssetEntry::Guid);
    ASSERT_NE(entry, entries.end());
    EXPECT_EQ(entry->EntityCount, 2u) << "`second` names the asset twice and counts once";
    scene.Notifications = 0;

    EXPECT_EQ(scene.Tracker.ClearAllReferencesToActive(missing), 3u);

    EXPECT_TRUE(scene.World.GetComponent<Components::GameLogicGraphRef>(scene.Referrer)->graphGuid.IsNull());
    EXPECT_TRUE(scene.World.GetComponent<Components::GameLogicGraphRef>(second)->graphGuid.IsNull());
    EXPECT_TRUE(scene.World.GetComponent<ReflectedGraphHolder>(second)->Graph.IsNull());
    EXPECT_EQ(scene.World.GetComponent<Components::GameLogicGraphRef>(other)->graphGuid.ToGuid(), otherMissing);
    EXPECT_FALSE(scene.Tracker.IsAssetMissing(missing));
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(otherMissing));
    EXPECT_EQ(scene.Notifications, 1);
}

// Undo brings each reference and the row back, and the scene is as saved again.
TEST(MissingAssetTrackerTests, ClearingAMissingAssetIsOneUndoStep)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    RegisterFields<ReflectedGraphHolder>();
    const GUID missing = GUID::Generate();
    ScannedScene scene(assets, missing);
    const ECS::EntityHandle second = AddReferrer(scene.World, missing);
    scene.World.AddComponentImmediate(second, ReflectedGraphHolder{Components::AssetRef<AssetType::Graph>(missing)});
    const auto namesMissing = [&scene, &missing, second] {
        return std::vector<bool>{
            scene.World.GetComponent<Components::GameLogicGraphRef>(scene.Referrer)->graphGuid.ToGuid() == missing,
            scene.World.GetComponent<Components::GameLogicGraphRef>(second)->graphGuid.ToGuid() == missing,
            scene.World.GetComponent<ReflectedGraphHolder>(second)->Graph.ToGuid() == missing};
    };
    const int document = 0; // stands for the scene document, which marks itself changed on each component change
    scene.Undo.MarkSaved(&document);
    const auto changes = scene.Changes.SubscribeComponentChanged(
        [&scene, &document](const auto&) { (void)scene.Undo.MarkDocumentChanged(&document); });

    ASSERT_EQ(scene.Tracker.ClearAllReferencesToActive(missing), 3u);
    EXPECT_EQ(namesMissing(), (std::vector<bool>{false, false, false}));
    EXPECT_EQ(scene.Undo.GetUndoCount(), 1u);
    EXPECT_FALSE(scene.Undo.IsAtSavedRevision(&document));

    scene.Undo.Undo();
    EXPECT_EQ(namesMissing(), (std::vector<bool>{true, true, true}));
    EXPECT_TRUE(scene.Undo.IsAtSavedRevision(&document));
    ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u) << "the undo brought the references back, but not the row";
    EXPECT_EQ(scene.Tracker.GetMissing().front().EntityCount, 2u);

    scene.Undo.Redo();
    EXPECT_EQ(namesMissing(), (std::vector<bool>{false, false, false}));
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
    scene.Changes.Unsubscribe(changes);
}

// The sky keeps the GUID and the path of its HDRI as text, and the menu of the Assets panel is on rows with a path.
TEST(MissingAssetTrackerTests, ClearingTheMissingHdriOfTheSkyCanBeUndone)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "Observatory"));
    const GUID missing = GUID::Generate();
    const std::string guidText = missing.ToString();
    constexpr std::string_view kPath = "Skies/dusk.hdr";
    Components::Skybox sky{};
    guidText.copy(sky.HDRIAssetGuid, sizeof(sky.HDRIAssetGuid) - 1);
    kPath.copy(sky.HDRIPath, sizeof(sky.HDRIPath) - 1);
    const ECS::EntityHandle entity = scene.World.CreateEntity();
    scene.World.AddComponentImmediate(entity, sky);
    scene.Tracker.RescanActive();
    const auto skyNow = [&scene, entity]() -> const Components::Skybox& {
        return *scene.World.GetComponent<Components::Skybox>(entity);
    };
    const auto rowHasThePath = [&scene, kPath] {
        return scene.Tracker.GetMissingCount() == 1u && scene.Tracker.GetMissing().front().AuthoredPath == kPath;
    };
    ASSERT_TRUE(rowHasThePath());

    ASSERT_EQ(scene.Tracker.ClearAllReferencesToActive(missing), 1u);
    EXPECT_EQ(skyNow().GetHDRIAssetGuid(), "");
    EXPECT_EQ(skyNow().GetHDRIPath(), "");
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);

    scene.Undo.Undo();
    EXPECT_EQ(skyNow().GetHDRIAssetGuid(), guidText);
    EXPECT_EQ(skyNow().GetHDRIPath(), kPath);
    EXPECT_TRUE(rowHasThePath());
}

// The row of a missing asset stands for each GUID that the registry resolves to it, so clearing the row clears them all.
TEST(MissingAssetTrackerTests, ClearingAMissingAssetClearsTheReferencesByItsFormerGuid)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const RenamedMissingAsset asset(assets.GetRegistry());
    ScannedScene scene(assets, asset.Former);
    ASSERT_TRUE(scene.Tracker.IsAssetMissing(asset.Missing));

    EXPECT_EQ(scene.Tracker.ClearAllReferencesToActive(asset.Missing), 1u);
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
}

// A deleted file can come back with the GUID that it had before its rename, and the scene can still name that GUID.
TEST(MissingAssetTrackerTests, AFileThatComesBackWithItsFormerGuidIsNotMissing)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const RenamedMissingAsset asset(assets.GetRegistry());
    ScannedScene scene(assets, asset.Former);
    ASSERT_TRUE(scene.Tracker.IsAssetMissing(asset.Missing));

    RegisterGraph(assets.GetRegistry(), "Returned", asset.Former);
    assets.FilesChanged.Invoke(std::span(&asset.Former, 1));
    scene.PreUiActions.FlushOnce();

    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
}

// The list can be older than the files when the user clicks: a reference to an asset that is there again stays.
TEST(MissingAssetTrackerTests, ClearingAnAssetThatCameBackClearsNothing)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const RenamedMissingAsset asset(assets.GetRegistry());
    ScannedScene scene(assets, asset.Former);
    ASSERT_TRUE(scene.Tracker.IsAssetMissing(asset.Missing));
    RegisterGraph(assets.GetRegistry(), "Restored", asset.Former);

    EXPECT_EQ(scene.Tracker.ClearAllReferencesToActive(asset.Missing), 0u);

    EXPECT_EQ(scene.World.GetComponent<Components::GameLogicGraphRef>(scene.Referrer)->graphGuid.ToGuid(), asset.Former);
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
    EXPECT_EQ(scene.Notifications, 1) << "the list is right again";
    EXPECT_EQ(scene.Undo.GetUndoCount(), 0u);
}

// The asset table keeps the row of a file that went while the project was closed. The file can be there again before a
// notice tells it: then the click clears nothing, and the row of the panel goes.
TEST(MissingAssetTrackerTests, ClearingAnAssetWhoseFileIsBackClearsNothing)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID graph = RegisterGraph(registry, "BackOnTheDisk");
    AssetMetadata row;
    ASSERT_TRUE(registry.TryGetAssetMetadata(graph, row));
    ASSERT_TRUE(std::filesystem::remove(row.Path));
    ScannedScene scene(assets, graph);
    ASSERT_TRUE(scene.Tracker.IsAssetMissing(graph));
    std::ofstream(row.Path.OnDisk(), std::ios::binary) << "{}";

    EXPECT_EQ(scene.Tracker.ClearAllReferencesToActive(graph), 0u);

    EXPECT_EQ(scene.World.GetComponent<Components::GameLogicGraphRef>(scene.Referrer)->graphGuid.ToGuid(), graph);
    EXPECT_EQ(scene.Tracker.GetMissingCount(), 0u);
    EXPECT_EQ(scene.Undo.GetUndoCount(), 0u);
}

// The archetype gives the schemas, and each entity answers for its own state: a component that a save leaves out names
// no asset, and its neighbor of the same archetype does.
TEST(MissingAssetTrackerTests, AComponentThatASaveLeavesOutNamesNoAsset)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const TestUtils::ScopedGameModule game;
    game.AddSchema(std::make_unique<WalkProbeSchema>());
    ScannedScene scene(assets, RegisterGraph(assets.GetRegistry(), "saved_state_referenced"));
    const GUID ofSaved = GUID::Generate();
    const GUID ofLeftOut = GUID::Generate();
    scene.World.AddComponentImmediate(scene.World.CreateEntity(), WalkProbe{.Asset = ofLeftOut, .IsSaved = false});
    scene.World.AddComponentImmediate(scene.World.CreateEntity(), WalkProbe{.Asset = ofSaved});

    scene.Tracker.RescanActive();

    EXPECT_TRUE(scene.Tracker.IsAssetMissing(ofSaved));
    EXPECT_FALSE(scene.Tracker.IsAssetMissing(ofLeftOut));
}

// A scan reads no record of an asset that the scene does not name: the records of 20 removed files add no allocation,
// also when the scan finds a missing asset and needs its last path.
TEST(MissingAssetTrackerTests, AScanReadsNoRecordOfAnAssetThatTheSceneDoesNotName)
{
    constexpr std::size_t kRemovedFiles = 20;
    for (const bool isMissing : {false, true})
    {
        SCOPED_TRACE(isMissing);
        const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_missing_records")};
        AssetManager assets;
        MountProjectThatKeepsRemovedAssets(assets, root.Path());
        {
            ScannedScene scene(assets, isMissing ? RegisterAndRemoveMaterial(assets, "named.material")
                                                 : RegisterGraph(assets.GetRegistry(), "records_referenced"));
            ASSERT_EQ(scene.Tracker.GetMissingCount(), isMissing ? 1u : 0u);
            const std::uint64_t before = AllocationsOfAScan(scene);
            for (std::size_t i = 0; i < kRemovedFiles; ++i)
                RegisterAndRemoveMaterial(assets, "removed_" + std::to_string(i) + ".material");
            ASSERT_EQ(assets.GetRegistry().GetMissingAssets().size(), kRemovedFiles + (isMissing ? 1 : 0));

            EXPECT_EQ(AllocationsOfAScan(scene), before);
        }
        assets.Shutdown();
    }
}

// A scan asks for each asset of the scene, so it takes the path of a record and copies nothing else: 50 dependencies on
// the record add no allocation.
TEST(MissingAssetTrackerTests, AScanCopiesOnlyThePathOfARecord)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    AssetRegistry& registry = assets.GetRegistry();
    const GUID graph = RegisterGraph(registry, "many_dependencies");
    ScannedScene scene(assets, graph);
    const std::uint64_t before = AllocationsOfAScan(scene);
    AssetMetadata record;
    ASSERT_TRUE(registry.TryGetAssetMetadata(graph, record));
    record.DependenciesExtracted = true; // Without it a registration keeps the dependencies that the record had.
    for (int i = 0; i < 50; ++i)
        record.DependencyPaths.push_back("Materials/of/a/long/folder/dependency_" + std::to_string(i) + ".material");
    ASSERT_TRUE(registry.RegisterAssetMetadata(record));
    ASSERT_TRUE(registry.TryGetAssetMetadata(graph, record));
    ASSERT_EQ(record.DependencyPaths.size(), 50u);

    EXPECT_EQ(AllocationsOfAScan(scene), before);
    EXPECT_EQ(registry.FindAssetPath(graph), record.Path);
    EXPECT_TRUE(registry.FindAssetPath(GUID::Generate()).empty());
}

TEST(MissingAssetTrackerTests, AMissingAssetIsListedInTheSpellingOfItsFile)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_missing_spelling")};
    const std::filesystem::path relative = std::filesystem::path("Props") / "Old Mill.material";
    AssetManager assets;
    MountProjectThatKeepsRemovedAssets(assets, root.Path());
    const GUID removed = RegisterAndRemoveMaterial(assets, relative);
    {
        const ScannedScene scene(assets, removed);

        ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
        EXPECT_EQ(scene.Tracker.GetMissing().front().LastKnownPath, PathToNativeUtf8(relative));
    }
    assets.Shutdown();
}

// An asset that nothing else needs can lose its row together with its file.
TEST(MissingAssetTrackerTests, AMissingAssetWithoutARowIsListedInTheSpellingOfItsFile)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_missing_spelling_no_row")};
    const std::filesystem::path relative = std::filesystem::path("Props") / "Old Mill.material";
    AssetManager assets;
    MountProjectThatKeepsRemovedAssets(assets, root.Path());
    const GUID removed = RegisterAndRemoveMaterial(assets, relative);
    {
        const auto project = assets.GetRegistry().ProjectSourcePinned();
        ASSERT_TRUE(project->Store->RemoveAsset(removed, nullptr));
        AssetDatabase::AssetRecord row;
        ASSERT_FALSE(project->Store->TryGetAsset(removed, row));

        const ScannedScene scene(assets, removed);

        ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
        EXPECT_EQ(scene.Tracker.GetMissing().front().LastKnownPath, PathToNativeUtf8(relative));
    }
    assets.Shutdown();
}

// The path that the scene names for a missing asset wins over the path that the registry last had for it.
TEST(MissingAssetTrackerTests, ThePathThatTheSceneNamesWinsOverTheRegistrysLastPath)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_missing_named_path")};
    AssetManager assets;
    MountProjectThatKeepsRemovedAssets(assets, root.Path());
    const GUID removed = RegisterAndRemoveMaterial(assets, "orphan.material");
    {
        ScannedScene scene(assets, removed);
        ASSERT_EQ(scene.Tracker.GetMissing().front().LastKnownPath, "orphan.material");

        scene.World.GetUnresolvedComponents().NoteUnresolvedReference(removed.ToString(), "Props/named.material");
        scene.Tracker.RescanActive();

        ASSERT_EQ(scene.Tracker.GetMissingCount(), 1u);
        EXPECT_EQ(scene.Tracker.GetMissing().front().LastKnownPath, "Props/named.material");
    }
    assets.Shutdown();
}

// The Assets panel shows a ghost tile for a missing asset in the folder that the asset had. A file that has the name
// now has a tile of its own, and no second one. A scene can spell the folder in another letter case, and its text can
// hold bytes that are no path.
TEST(MissingAssetTrackerTests, AMissingAssetHasOneGhostTileInItsFolder)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_missing_tile")};
    AssetManager assets;
    MountProjectThatKeepsRemovedAssets(assets, root.Path());
    {
        ScannedScene scene(assets, RegisterAndRemoveMaterial(assets, "Rooms/attic.material"));
        const std::filesystem::path assetsRoot = assets.GetRegistry().GetAssetRoot();
        std::ofstream(assetsRoot / "Rooms" / "Dusk.material", std::ios::binary) << "{}";
        for (const char* path : {"Rooms/Dusk.material", "rooms/Cellar.material", "Rooms/\xFF.material"})
        {
            const GUID lost = GUID::Generate();
            AddReferrer(scene.World, lost);
            scene.World.GetUnresolvedComponents().NoteUnresolvedReference(lost.ToString(), path);
        }
        scene.Tracker.RescanActive();
        ASSERT_EQ(scene.Tracker.GetMissingCount(), 4u);

        const FolderTiles tiles = TilesOf(scene.Tracker, assetsRoot, assetsRoot / "Rooms");
        EXPECT_EQ(tiles.Files, std::vector<std::string>{"Dusk.material"});
        EXPECT_EQ(tiles.LostAssets, (std::vector<std::string>{"Cellar.material", "attic.material"}));
    }
    assets.Shutdown();
}
