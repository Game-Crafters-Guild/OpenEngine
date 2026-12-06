// The missing-asset tracker queues one rescan per frame for a changed-file batch that names a GUID
// the scene references or a deleted file, and notifies only when the set of missing assets changed.
// Play and Stop walk no scene, unless a scan ran during Play. A built-in primitive mesh or material is never missing.

#include <gtest/gtest.h>

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/GameLogicGraphRef.h"
#include "Core/DeferredActionQueue.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "Editor/Hierarchy/HierarchyEnableState.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "MissingAssetTracker.h"
#include "PlayMode/PlayModeManager.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <span>
#include <utility>

using namespace GameEngine;

namespace
{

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
    return engine;
}

// A graph in the registry, with no file behind it: the tracker reads metadata only.
GUID RegisterGraph(AssetRegistry& registry, const std::string& name)
{
    AssetMetadata meta{};
    meta.Guid = GUID::Generate();
    meta.Type = AssetType::Graph;
    meta.Name = name;
    meta.Extension = ".graph";
    meta.Path = registry.GetAssetRoot() / "Graphs" / (name + ".graph");
    EXPECT_TRUE(registry.RegisterAssetMetadata(meta));
    return meta.Guid;
}

ECS::EntityHandle AddReferrer(ECS::World& world, const GUID& graph)
{
    Components::GameLogicGraphRef reference{};
    reference.graphGuid = Components::AssetRef<AssetType::Graph>(graph);
    const ECS::EntityHandle referrer = world.CreateEntity();
    world.AddComponentImmediate(referrer, reference);
    return referrer;
}

// A scene with one entity that references `graph`, and a tracker bound to it after one scan.
struct ScannedScene
{
    ECS::World World;
    DeferredActionQueue PreUiActions;
    Editor::EditorChangeNotifications Changes;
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
        Tracker.Bind(&Context, &PreUiActions);
        Tracker.RescanActive();
        Subscription = Tracker.AddListener([this]() { ++Notifications; });
    }
};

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

    assets.GetRegistry().UnregisterAsset(graph);
    assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
    scene.PreUiActions.FlushOnce();
    assets.FilesChanged.Invoke(std::span<const GUID>(&graph, 1));
    scene.PreUiActions.FlushOnce();

    EXPECT_EQ(scene.Notifications, 1) << "the second batch leaves the missing set as it is";
    EXPECT_TRUE(scene.Tracker.IsAssetMissing(graph));
}

TEST(MissingAssetTrackerTests, TwoBatchesInOneFrameRescanOnce)
{
    AssetManager& assets = StartedEngine().GetAssetManager();
    const GUID graph = RegisterGraph(assets.GetRegistry(), "Sentry");
    ScannedScene scene(assets, graph);
    const uint32_t version = scene.Tracker.GetVersion();

    assets.GetRegistry().UnregisterAsset(graph);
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

    assets.GetRegistry().UnregisterAsset(assigned);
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
    assets.GetRegistry().UnregisterAsset(graph);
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
}
