// A prefab file change in the editor: Play mode holds it back until Stop, and the prefab feature tells
// the panels that the instances of a world changed. The start of Play loads the prefabs that the scene names, and Stop
// brings the scene back whole when the game loaded another one. An undo leaves each part of an instance a part, also
// after a save.

#include <gtest/gtest.h>

#include "DebugServer/Components/ParentWrite.h"
#include "Editor/Hierarchy/HierarchyEmptyParent.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Hierarchy/HierarchyReparent.h"
#include "EditorChangeNotifications.h"
#include "PlayMode/PlayModeManager.h"
#include "Prefabs/PrefabHierarchyRows.h"
#include "Prefabs/PrefabInstanceDescriptions.h"
#include "Prefabs/PrefabService.h"
#include "Scene/SceneDocumentManager.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/ReparentReorderEntitiesCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FollowedAssetPath.h"
#include "Components/AssetRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Reflection.h"
#include "ECS/World.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/PrefabSpawn.h"
#include "Scene/SceneIO.h"
#include "SceneProbeRegistration.h"
#include "Types/PathUtils.h"
#include "../ScopedFileSizeLimit.h"
#include "../ScopedReadOnlyFile.h"
#include "../TestLinks.h"
#include "../TestTempDir.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <stop_token>
#include <thread>
#endif

// A component that names the prefab that it spawns.
struct PrefabPropagationSpawner
{
    GameEngine::Components::PrefabRef Prefab;
};
GE_REFLECT(PrefabPropagationSpawner, Prefab);

namespace GameEngine
{
namespace
{

constexpr std::string_view kCratePrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "[entity id=\"lid\" parent=\"root\"]\n"
                                          "Name.value = \"Lid\"\n";
constexpr std::string_view kCrateTopPrefab = "[prefab version=1]\n"
                                             "[entity id=\"root\"]\n"
                                             "[entity id=\"lid\" parent=\"root\"]\n"
                                             "Name.value = \"Top\"\n";

class PrefabPropagationTests : public ::testing::Test
{
  protected:
    void SetUp() override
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
        m_Folder = engine.GetAssetManager().GetAssetRoot() /
                   ("ge_prefab_propagation_" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        m_File = (m_Folder / "Crate.prefab").lexically_normal();
        std::filesystem::create_directories(m_Folder);
        std::ofstream(m_File, std::ios::binary) << kCratePrefab;
        ASSERT_TRUE(engine.GetAssetManager().GetRegistry().RegisterAssetByPath(m_File).IsOk());
        m_Prefab = engine.GetAssetManager().ResolveAssetGuid(m_File);
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Folder, ec);
    }

    ECS::EntityHandle Place(ECS::World& world)
    {
        Components::Transform at{};
        at.SetIdentity();
        return Editor::PrefabService(EngineCore::GetInstance().GetAssetManager()).Place(world, m_File, at, {});
    }

    // Writes `text` to the prefab file and rebuilds it, as the file watcher's report does.
    void ChangeOnDisk(std::string_view text)
    {
        std::ofstream(m_File, std::ios::binary | std::ios::trunc) << text;
        Scene::RebuildPrefab(m_Prefab);
    }

    std::filesystem::path Write(const std::string& file, std::string_view text) const
    {
        const std::filesystem::path path = (m_Folder / file).lexically_normal();
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        return path;
    }

    static void Load(ECS::World& world, const std::filesystem::path& scene,
                     const Scene::SceneInstantiateOptions& instantiateOptions = {})
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        Scene::AssetManagerSceneResolver resolver(assets, assets.GetAssetRoot(),
                                                  Scene::AssetManagerSceneResolver::UnknownFile::Register);
        Scene::SceneReadOptions options;
        options.AssetResolver = &resolver;
        options.AssetRootOverride = assets.GetAssetRoot();
        const auto loaded = Scene::ReadSceneInto(world, scene, options, instantiateOptions);
        ASSERT_TRUE(loaded) << loaded.Error->message;
    }

    static std::string TextOf(const std::filesystem::path& file)
    {
        std::ifstream text(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(text), std::istreambuf_iterator<char>()};
    }

    // The text of a save of `world` to `file`.
    std::string Save(ECS::World& world, const std::string& file) const
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        Scene::AssetManagerSceneResolver resolver(assets, assets.GetAssetRoot(),
                                                  Scene::AssetManagerSceneResolver::UnknownFile::Register);
        Scene::SceneWriteOptions options;
        options.assetResolver = &resolver;
        const auto written = Scene::WriteSceneFile(world, m_Folder / file, options);
        EXPECT_TRUE(written) << written.Error->message;
        std::ifstream saved(m_Folder / file, std::ios::binary);
        return {std::istreambuf_iterator<char>(saved), std::istreambuf_iterator<char>()};
    }

    static std::string NameOf(const ECS::World& world, ECS::EntityHandle entity)
    {
        const auto* name = world.GetComponent<Components::Name>(entity);
        return name ? std::string(name->View()) : std::string();
    }

    std::filesystem::path m_Folder;
    std::filesystem::path m_File;
    GUID m_Prefab;
};

} // namespace

// Design 2.5: the play session is the scene as it was at Play, so a prefab file change made during Play
// does not reach it. Stop restores the scene, which then takes the change.
TEST_F(PrefabPropagationTests, AChangeDuringPlayReachesTheSceneAtStop)
{
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    const ECS::EntityHandle root = Place(*world);
    ASSERT_TRUE(root.IsValid());
    const std::vector<ECS::EntityHandle> children = Components::ChildrenOf(*world, root);
    ASSERT_EQ(children.size(), 1u);
    const ECS::EntityHandle lid = children.front();

    Editor::UndoRedoService undo;
    Editor::EditorChangeNotifications notifications;
    Editor::PlayModeManager playMode;
    playMode.SetUndoRedo(&undo);
    playMode.SetChangeNotifications(&notifications);
    playMode.SetWorld(world);
    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), Editor::PlayModeState::Play);

    ChangeOnDisk(kCrateTopPrefab);
    EXPECT_EQ(NameOf(*world, lid), "Lid") << "the play session took the change";

    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), Editor::PlayModeState::Edit);
    ASSERT_TRUE(world->IsValid(lid));
    EXPECT_EQ(NameOf(*world, lid), "Top") << "the scene did not take the change at Stop";
    world->Clear();
}

// The game loads its next level during Play, which clears the world.
TEST_F(PrefabPropagationTests, AChangeDuringPlayReachesTheSceneAtStopAfterTheGameLoadedAnotherScene)
{
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    const ECS::EntityHandle root = Place(*world);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = Components::ChildrenOf(*world, root).front();

    Editor::PlayModeManager playMode;
    playMode.SetWorld(world);
    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), Editor::PlayModeState::Play);
    world->Clear();
    ChangeOnDisk(kCrateTopPrefab);
    playMode.ExitPlayMode();
    ASSERT_TRUE(world->IsValid(lid));
    EXPECT_EQ(NameOf(*world, lid), "Top");

    playMode.EnterPlayMode();
    Components::Transform at{};
    at.SetIdentity();
    EXPECT_TRUE(Scene::SpawnPrefab(*world, m_Prefab, at, {}).IsValid()) << "the next Play cannot spawn the prefab";
    playMode.ExitPlayMode();
    world->Clear();
}

// The scene has a component of a module that is not loaded, a value that the load cannot read, the path of a missing
// material, and an override that is equal to the value of the prefab. No component holds one of these.
TEST_F(PrefabPropagationTests, ASaveAfterTheGameLoadedAnotherSceneInPlayWritesTheSameScene)
{
    const std::vector<std::string> besideTheComponents = {"NoModuleHasThis.Height = 3", "Light.type = NotANumber",
                                                          "Gone.material", "lid/Name.value = \"Lid\""};
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    ASSERT_NO_FATAL_FAILURE(Load(*world, Write("Camp.scene",
                                               "[scene name=\"Camp\" version=1]\n"
                                               "[resource id=\"crate\" path=\"" +
                                                   m_Folder.filename().generic_string() +
                                                   "/Crate.prefab\"]\n"
                                                   "[entity id=\"lamp\"]\n"
                                                   "NoModuleHasThis.Height = 3\n"
                                                   "Light.type = NotANumber\n"
                                                   "MeshRenderer.material = [path=\"Gone.material\" "
                                                   "guid=\"0f3f3a52-1111-4222-8333-944455556666\"]\n"
                                                   "[prefab id=\"placed\" source=\"crate\"]\n"
                                                   "lid/Name.value = \"Lid\"\n")));
    const std::string before = Save(*world, "Camp.scene");
    for (const std::string& text : besideTheComponents)
        EXPECT_NE(before.find(text), std::string::npos) << text << " is not in\n" << before;

    Editor::PlayModeManager playMode;
    playMode.SetWorld(world);
    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), Editor::PlayModeState::Play);
    ASSERT_NO_FATAL_FAILURE(Load(*world, Write("Next.scene", "[scene name=\"Next\" version=1]\n[entity id=\"door\"]\n"
                                                             "Name.value = \"Door\"\n")));
    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), Editor::PlayModeState::Edit);

    EXPECT_EQ(Save(*world, "Camp.scene"), before);
    world->Clear();
}

// The change of the prefab file comes after Stop. When it does not reach the instances, the next save makes their old
// values overrides.
TEST_F(PrefabPropagationTests, AChangeAfterStopReachesTheSavedSceneAfterTheGameLoadedAnotherScene)
{
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    ASSERT_NO_FATAL_FAILURE(Load(*world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n"
                                                             "[resource id=\"crate\" path=\"" +
                                                                 m_Folder.filename().generic_string() +
                                                                 "/Crate.prefab\"]\n"
                                                                 "[prefab id=\"placed\" source=\"crate\"]\n")));
    Editor::PlayModeManager playMode;
    playMode.SetWorld(world);
    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), Editor::PlayModeState::Play);
    ASSERT_NO_FATAL_FAILURE(Load(*world, Write("Next.scene", "[scene name=\"Next\" version=1]\n[entity id=\"door\"]\n"
                                                             "Name.value = \"Door\"\n")));
    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), Editor::PlayModeState::Edit);

    ChangeOnDisk(kCrateTopPrefab);
    const std::string saved = Save(*world, "Camp.scene");
    EXPECT_EQ(saved.find("Lid"), std::string::npos) << "the save made the old value an override:\n" << saved;

    ASSERT_NO_FATAL_FAILURE(Load(*world, m_Folder / "Camp.scene"));
    std::vector<std::string> names;
    for (const ECS::EntityHandle entity : world->GetAliveEntitiesSnapshot())
        names.push_back(NameOf(*world, entity));
    EXPECT_NE(std::find(names.begin(), names.end(), "Top"), names.end()) << "the change of the prefab is lost";
    world->Clear();
}

// The Inspector sets the field after the scene was opened, so nothing loaded the prefab. A game that spawns it from an
// OnStart gets it.
TEST_F(PrefabPropagationTests, PlayLoadsThePrefabOfAFieldThatWasSetInTheOpenScene)
{
    RegisterProbe<PrefabPropagationSpawner>("PrefabPropagationSpawner");
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    world->AddComponentImmediate(world->CreateEntity(), PrefabPropagationSpawner{Components::PrefabRef(m_Prefab)});
    Components::Transform at{};
    at.SetIdentity();
    ASSERT_FALSE(Scene::SpawnPrefab(*world, m_Prefab, at, {}).IsValid()) << "the prefab is loaded before Play";

    Editor::PlayModeManager playMode;
    playMode.SetWorld(world);
    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), Editor::PlayModeState::Play);
    EXPECT_TRUE(Scene::SpawnPrefab(*world, m_Prefab, at, {}).IsValid());
    playMode.ExitPlayMode();
    world->Clear();
}

// The prefab feature turns a change of a world's instances into a structure change of that world, so
// the Hierarchy and the Inspector read the world again.
TEST_F(PrefabPropagationTests, AFileChangeTellsThePanelsThatTheWorldChanged)
{
    // The registration keeps the channel for the rest of the process.
    static Editor::EditorChangeNotifications notifications;
    Editor::RegisterPrefabEditor(notifications, nullptr, nullptr, {}, {});
    ECS::World world;
    ASSERT_TRUE(Place(world).IsValid());
    int changes = 0;
    const auto token = notifications.SubscribeWorldStructureChanged(
        [&changes, &world](const Editor::EditorChangeNotifications::WorldStructureChangedEvent& event)
        {
            if (event.world == &world)
                ++changes;
        });

    ChangeOnDisk(kCrateTopPrefab);

    EXPECT_EQ(changes, 1);
    notifications.Unsubscribe(token);
}

// A prefab file change is no edit of the scene: the scene stays clean after a rewrite that changes nothing,
// after a change that reaches the instances, and after a deferred world resumes and takes a change.
TEST_F(PrefabPropagationTests, AFileChangeLeavesTheSceneClean)
{
    // The registration keeps the channel for the rest of the process.
    static Editor::EditorChangeNotifications notifications;
    Editor::RegisterPrefabEditor(notifications, nullptr, nullptr, {}, {});
    ECS::World world;
    ASSERT_TRUE(Place(world).IsValid());
    Editor::SceneDocumentManager document;
    document.SetChangeNotifications(&notifications);
    document.SetWorld(&world);
    document.MarkClean();

    ChangeOnDisk(kCratePrefab);
    EXPECT_FALSE(document.IsDirty()) << "a rewrite that changes nothing marked the scene dirty";
    ChangeOnDisk(kCrateTopPrefab);
    EXPECT_FALSE(document.IsDirty()) << "a change of the instances marked the scene dirty";
    Scene::SetPrefabPropagationDeferred(world, true);
    ChangeOnDisk(kCratePrefab);
    Scene::SetPrefabPropagationDeferred(world, false);
    EXPECT_FALSE(document.IsDirty()) << "the resume marked the scene dirty";
}

// Takes `entity` to the top of the scene as a drag in the Hierarchy does, as one step of `undo`.
void DragToTheTop(ECS::World& world, Editor::UndoRedoService& undo, ECS::EntityHandle entity)
{
    const ECS::EntityHandle moved[] = {entity};
    Editor::HierarchyMoveStates states = Editor::MoveEntitiesKeepingWorldPose(world, moved, ECS::EntityHandle{}, 0);
    undo.CommitAlreadyApplied(std::make_unique<Editor::ReparentReorderEntitiesCommand>(
        "Reparent Entities", &world, nullptr, moved, std::move(states)));
}

void DragOut(ECS::World& world, ECS::EntityHandle crate)
{
    Editor::UndoRedoService undo;
    DragToTheTop(world, undo, crate);
}

// Takes `crate` to the top of the scene as set_component's Parent does.
void WriteNoParent(ECS::World& world, ECS::EntityHandle crate)
{
    EXPECT_EQ(Editor::WriteParent(world, crate, ECS::EntityHandle{}), "");
}

// A crate leaves the yard that holds it, by a drag of a person or by a request of an agent. The scene has no other
// crate.
TEST_F(PrefabPropagationTests, AnInstanceThatLeavesAnotherOneTakesTheChangesOfItsFile)
{
    const std::string folder = m_Folder.filename().generic_string();
    (void)Write("Yard.prefab", "[prefab version=1]\n[resource id=\"crate\" path=\"" + folder +
                                   "/Crate.prefab\"]\n[entity id=\"root\"]\n"
                                   "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n");
    const std::filesystem::path scene =
        Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[resource id=\"yard\" path=\"" + folder +
                                "/Yard.prefab\"]\n[prefab id=\"yard\" source=\"yard\"]\n");
    struct Move
    {
        const char* Name;
        void (*Apply)(ECS::World&, ECS::EntityHandle);
        bool SavesBeforeTheChange;
    };
    for (const Move& move : {Move{"drag", DragOut, false}, Move{"drag, save", DragOut, true},
                             Move{"request", WriteNoParent, false}, Move{"request, save", WriteNoParent, true}})
    {
        SCOPED_TRACE(move.Name);
        ChangeOnDisk(kCratePrefab);
        ECS::World world;
        ASSERT_NO_FATAL_FAILURE(Load(world, scene));
        const std::vector<ECS::EntityHandle> entities = world.GetAliveEntitiesSnapshot();
        const auto lid = std::ranges::find_if(entities, [&world](ECS::EntityHandle entity)
                                              { return NameOf(world, entity) == "Lid"; });
        ASSERT_NE(lid, entities.end());

        move.Apply(world, Editor::GetEffectiveParent(world, *lid));
        if (move.SavesBeforeTheChange)
            (void)Save(world, "Away.scene");
        ChangeOnDisk(kCrateTopPrefab);

        EXPECT_EQ(NameOf(world, *lid), "Top");
        const std::string saved = Save(world, "Away.scene");
        EXPECT_EQ(saved.find("\"Lid\""), std::string::npos) << saved;
    }
}

// set_component's Parent refuses a parent that is not alive, and one that makes a loop. The world stays as it was.
TEST_F(PrefabPropagationTests, AParentRequestThatCannotBeRefusesWithTheReason)
{
    ECS::World world;
    const ECS::EntityHandle root = Place(world);
    const std::vector<ECS::EntityHandle> children = Editor::ChildrenInHierarchyOrder(world, root);
    ASSERT_EQ(children.size(), 1u);
    const ECS::EntityHandle gone = world.CreateEntity();
    world.DestroyEntityImmediate(gone);

    EXPECT_EQ(Editor::WriteParent(world, children[0], gone), "Invalid parent entity");
    for (const ECS::EntityHandle under : {root, children[0]})
        EXPECT_EQ(Editor::WriteParent(world, root, under),
                  "Cannot parent an entity to itself or to an entity under it");

    EXPECT_FALSE(Editor::GetEffectiveParent(world, root).IsValid());
    EXPECT_EQ(Editor::GetEffectiveParent(world, children[0]), root);
}

// A person drags a part out of its instance, saves, and takes the drag back. The handle is a part under the lid.
TEST_F(PrefabPropagationTests, AnUndoneDragOutOfAnInstanceLeavesTheSceneAsItWasAlsoAfterASave)
{
    constexpr std::string_view kHandle = "[entity id=\"handle\" parent=\"lid\"]\nName.value = \"Handle\"\n";
    ChangeOnDisk(std::string(kCratePrefab).append(kHandle));
    ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    ASSERT_NO_FATAL_FAILURE(Load(*world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n"
                                                             "[resource id=\"crate\" path=\"" +
                                                                 m_Folder.filename().generic_string() +
                                                                 "/Crate.prefab\"]\n"
                                                                 "[prefab id=\"placed\" source=\"crate\"]\n")));
    const std::string before = Save(*world, "Camp.scene");
    const std::vector<ECS::EntityHandle> entities = world->GetAliveEntitiesSnapshot();
    ASSERT_EQ(entities.size(), 3u);
    const auto lid = std::ranges::find_if(entities, [&](ECS::EntityHandle entity)
                                          { return NameOf(*world, entity) == "Lid"; });
    ASSERT_NE(lid, entities.end());

    Editor::UndoRedoService undo;
    DragToTheTop(*world, undo, *lid);
    const std::string away = Save(*world, "Camp.scene");
    ASSERT_NE(away.find("-entity lid"), std::string::npos) << away;

    undo.Undo();
    EXPECT_EQ(Save(*world, "Camp.scene"), before);
    undo.Redo();
    EXPECT_EQ(Save(*world, "Camp.scene"), away);
    undo.Undo();
    ChangeOnDisk(std::string(kCrateTopPrefab).append(kHandle));
    EXPECT_EQ(NameOf(*world, *lid), "Top") << "a change of the prefab does not reach the part";
    world->Clear();
}

void Delete(ECS::World& world, Editor::UndoRedoService& undo, ECS::EntityHandle entity)
{
    undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
        "Delete Entity", &world, nullptr, Editor::DeleteEntitiesCommand::CollectSubtree(world, entity)));
}

void PutUnderANewParent(ECS::World& world, Editor::UndoRedoService& undo, ECS::EntityHandle entity)
{
    undo.CommitAlreadyApplied(
        Editor::CreateEmptyParent(world, nullptr, std::span(&entity, 1), Components::MakeName("Group")).Command);
}

ECS::EntityHandle FindByName(ECS::World& world, std::string_view name)
{
    for (const ECS::EntityHandle entity : world.GetAliveEntitiesSnapshot())
    {
        const auto* found = world.GetComponent<Components::Name>(entity);
        if (found && found->View() == name)
            return entity;
    }
    return {};
}

// What the instance at `root` says about each of its entities, for example "Lid is a part".
std::vector<std::string> NamedParts(ECS::World& world, ECS::EntityHandle root)
{
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    EXPECT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, described));
    std::vector<std::string> named;
    for (const Scene::PrefabInstanceEntity& entry : described)
        named.push_back(std::format("{} is {}", world.GetComponent<Components::Name>(entry.Entity)->View(),
                                    entry.AddedOnInstance ? "an object" : "a part"));
    std::ranges::sort(named);
    return named;
}

// The scene id of each entity that has one, in the order of the text.
std::vector<std::string> SceneIds(ECS::World& world)
{
    std::vector<std::string> ids;
    for (const ECS::EntityHandle entity : world.GetAliveEntitiesSnapshot())
    {
        if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity))
            ids.emplace_back(tag->View());
    }
    std::ranges::sort(ids);
    return ids;
}

// A person takes the lid of a crate away, saves, and takes the step back. The crate came with a scene that was added to
// the open one, so the save gives it another scene id. The lid and its handle are parts of the crate again.
TEST_F(PrefabPropagationTests, AnUndoneStepMakesThePartsPartsAgainAlsoWhenASaveGaveTheInstanceAnotherId)
{
    ChangeOnDisk(std::string(kCratePrefab).append("[entity id=\"handle\" parent=\"lid\"]\nName.value = \"Handle\"\n"));
    const std::string folder = m_Folder.filename().generic_string();
    const std::string crateResource = "[resource id=\"crate\" path=\"" + folder + "/Crate.prefab\"]\n";
    (void)Write("Yard.prefab", "[prefab version=1]\n" + crateResource +
                                   "[entity id=\"root\"]\n[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n"
                                   "Name.value = \"Crate\"\n");
    const std::filesystem::path start = Write("Start.scene", "[scene name=\"Start\" version=1]\n");
    const auto crateScene = [&crateResource](const std::string& id)
    {
        return "[scene name=\"House\" version=1]\n" + crateResource + "[prefab id=\"" + id +
               "\" source=\"crate\"]\nName.value = \"Crate\"\n";
    };
    const std::string yardScene = "[scene name=\"House\" version=1]\n[resource id=\"yard\" path=\"" + folder +
                                  "/Yard.prefab\"]\n[prefab id=\"yard\" source=\"yard\"]\nName.value = \"Yard\"\n";
    struct Form
    {
        const char* Name;
        std::string AddedScene;
        bool LeavesTheYard; // a person takes the crate out of the yard first
    };
    struct Step
    {
        const char* Name;
        void (*Apply)(ECS::World&, Editor::UndoRedoService&, ECS::EntityHandle);
    };
    for (const Form& form : {Form{"crate", crateScene("crate"), false}, Form{"crate out of a yard", yardScene, true},
                             Form{"crate with a long id", crateScene(std::string(80, 'c')), false}})
    {
        for (const Step& step :
             {Step{"delete", Delete}, Step{"drag", DragToTheTop}, Step{"new parent", PutUnderANewParent}})
        {
            for (const bool saves : {false, true})
            {
                SCOPED_TRACE(std::format("{}, {}, {}", form.Name, step.Name, saves ? "saves" : "no save"));
                const std::filesystem::path house = Write("House.scene", form.AddedScene);
                const auto open = [&](ECS::World& world, Editor::UndoRedoService& undo)
                {
                    ASSERT_NO_FATAL_FAILURE(Load(world, start));
                    ASSERT_NO_FATAL_FAILURE(Load(world, house, {.ClearWorldFirst = false}));
                    if (form.LeavesTheYard)
                        DragToTheTop(world, undo, FindByName(world, "Crate"));
                };
                ECS::World untouched;
                Editor::UndoRedoService untouchedUndo;
                ASSERT_NO_FATAL_FAILURE(open(untouched, untouchedUndo));
                const std::string expected = Save(untouched, "Camp.scene");

                ECS::World world;
                Editor::UndoRedoService undo;
                ASSERT_NO_FATAL_FAILURE(open(world, undo));
                const ECS::EntityHandle crate = FindByName(world, "Crate");
                const std::vector<std::string> parts = NamedParts(world, crate);
                ASSERT_EQ(parts, (std::vector<std::string>{"Crate is a part", "Handle is a part", "Lid is a part"}));

                const std::vector<std::string> ids = SceneIds(world);

                step.Apply(world, undo, FindByName(world, "Lid"));
                std::string away;
                if (saves)
                {
                    away = Save(world, "Camp.scene");
                    EXPECT_NE(away.find("-entity lid"), std::string::npos) << away;
                    (void)Save(world, "Other.scene");
                }
                undo.Undo();
                EXPECT_EQ(NamedParts(world, crate), parts);
                if (saves)
                    EXPECT_EQ(Save(world, "Camp.scene"), expected);
                else
                    EXPECT_EQ(SceneIds(world), ids) << "without a save, each id is still right";
                undo.Redo();
                if (saves)
                    EXPECT_EQ(Save(world, "Camp.scene"), away);
                undo.Undo();
                EXPECT_EQ(NamedParts(world, crate), parts);
                EXPECT_EQ(Save(world, "Camp.scene"), expected);

                if (!form.LeavesTheYard)
                    continue;
                undo.Undo();
                EXPECT_EQ(NamedParts(world, FindByName(world, "Yard")),
                          (std::vector<std::string>{"Crate is a part", "Handle is a part", "Lid is a part",
                                                    "Yard is a part"}));
            }
        }
    }
}

// A person drags a whole crate, the file of the crate puts the knob under another part, and the person takes the drag
// back. The knob stays a part, also in a crate that left the yard with the drag.
TEST_F(PrefabPropagationTests, AnUndoneDragKeepsAPartThatTheFileMovedSince)
{
    const auto crateWithKnobUnder = [](const std::string& part)
    {
        return std::string(kCratePrefab) + "[entity id=\"side\" parent=\"root\"]\nName.value = \"Side\"\n" +
               "[entity id=\"knob\" parent=\"" + part + "\"]\nName.value = \"Knob\"\n";
    };
    const std::string folder = m_Folder.filename().generic_string();
    ChangeOnDisk(crateWithKnobUnder("lid"));
    (void)Write("Yard.prefab", "[prefab version=1]\n[resource id=\"crate\" path=\"" + folder +
                                   "/Crate.prefab\"]\n[entity id=\"root\"]\n"
                                   "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\nName.value = \"Crate\"\n");
    for (const std::string& prefab : {std::string("Crate"), std::string("Yard")})
    {
        SCOPED_TRACE(prefab);
        ChangeOnDisk(crateWithKnobUnder("lid"));
        ECS::World world;
        const std::filesystem::path camp =
            Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[resource id=\"used\" path=\"" + folder + "/" +
                                    prefab + ".prefab\"]\n[entity id=\"group\"]\n[prefab id=\"placed\" source=\"used\" "
                                    "parent=\"group\"]\nName.value = \"" + prefab + "\"\n");
        ASSERT_NO_FATAL_FAILURE(Load(world, camp));
        const ECS::EntityHandle root = FindByName(world, prefab);
        Editor::UndoRedoService undo;
        DragToTheTop(world, undo, FindByName(world, "Crate"));

        ChangeOnDisk(crateWithKnobUnder("side"));
        const ECS::EntityHandle knob = FindByName(world, "Knob");
        ASSERT_EQ(Editor::GetEffectiveParent(world, knob), FindByName(world, "Side"));
        undo.Undo();

        std::vector<std::string> parts{"Crate is a part", "Knob is a part", "Lid is a part", "Side is a part"};
        if (prefab == "Yard")
            parts.push_back("Yard is a part");
        EXPECT_EQ(NamedParts(world, root), parts);
        const std::string saved = Save(world, "Saved.scene");
        EXPECT_EQ(saved.find("Knob"), std::string::npos) << saved;
        EXPECT_EQ(saved.find("-entity"), std::string::npos) << saved;
    }
}

// A person applies a value of a crate's root to the prefab, saves, and takes the step back. The save gave the crate of
// the added scene another scene id, and the crate keeps that one: the ids of its parts follow from it.
TEST_F(PrefabPropagationTests, AnUndoneApplyLeavesTheInstanceTheIdThatASaveGaveIt)
{
    using Components::NavigationSurface;
    ChangeOnDisk("[prefab version=1]\n[entity id=\"root\"]\nNavigationSurface.AgentRadius = 1\n"
                 "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n");
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(Load(world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n")));
    const std::filesystem::path house =
        Write("House.scene", "[scene name=\"House\" version=1]\n[resource id=\"crate\" path=\"" +
                                 m_Folder.filename().generic_string() +
                                 "/Crate.prefab\"]\n[prefab id=\"crate\" source=\"crate\"]\nName.value = \"Crate\"\n"
                                 "NavigationSurface.AgentRadius = 2\n");
    ASSERT_NO_FATAL_FAILURE(Load(world, house, {.ClearWorldFirst = false}));
    const ECS::EntityHandle crate = FindByName(world, "Crate");
    const std::vector<std::string> parts = NamedParts(world, crate);
    ASSERT_EQ(parts, (std::vector<std::string>{"Crate is a part", "Lid is a part"}));

    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget radius{crate,
                                             {Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&radius, 1), &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const std::string applied = Save(world, "Camp.scene");
    ASSERT_EQ(applied.find("AgentRadius"), std::string::npos) << applied;

    undo.Undo();
    EXPECT_EQ(NamedParts(world, crate), parts);
    EXPECT_EQ(world.GetComponent<NavigationSurface>(crate)->AgentRadius, 2.0f);
    const std::string undone = Save(world, "Camp.scene");
    EXPECT_NE(undone.find("AgentRadius = 2"), std::string::npos) << undone;
    EXPECT_EQ(undone.find("-entity lid"), std::string::npos) << undone;
}

// A person applies a value to a prefab and then moves its file to another folder. The undo and the redo write the prefab
// there and make no file at the old path, and the instances show each text.
TEST_F(PrefabPropagationTests, TheReplaysOfAnApplyFindThePrefabThatTheUserMoved)
{
    using Components::NavigationSurface;
    const std::string before = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "NavigationSurface.AgentRadius = 1\n";
    ChangeOnDisk(before);
    ECS::World world;
    const ECS::EntityHandle crate = Place(world);
    const ECS::EntityHandle other = Place(world);
    ASSERT_TRUE(crate.IsValid() && other.IsValid());
    world.GetComponentForWrite<NavigationSurface>(crate)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget radius{crate,
                                             {Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&radius, 1), &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const std::string applied = TextOf(m_File);
    ASSERT_NE(applied, before);

    const std::filesystem::path moved = m_Folder / "Moved" / "Crate.prefab";
    std::filesystem::create_directories(moved.parent_path());
    std::filesystem::rename(m_File, moved);
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(m_File, moved));
    undo.Undo();
    EXPECT_EQ(TextOf(moved), before);
    EXPECT_EQ(world.GetComponent<NavigationSurface>(other)->AgentRadius, 1.0f);
    undo.Redo();
    EXPECT_EQ(TextOf(moved), applied);
    EXPECT_EQ(world.GetComponent<NavigationSurface>(other)->AgentRadius, 2.0f);
    EXPECT_FALSE(std::filesystem::exists(m_File)) << "a second prefab is at the old path";
}

// One Apply writes two prefabs, and a pull changes one of them. The undo changes neither until the user gives that
// change up, and the redo then brings it back.
TEST_F(PrefabPropagationTests, AnUndoOfAnApplyToTwoPrefabsAsksWhenOneOfThemChanged)
{
    using Components::NavigationSurface;
    const std::string before = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "NavigationSurface.AgentRadius = 1\n";
    ChangeOnDisk(before);
    const std::filesystem::path second = Write("Barrel.prefab", before);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(second).IsOk());
    ECS::World world;
    Components::Transform at{};
    at.SetIdentity();
    const ECS::EntityHandle crate = Place(world);
    const ECS::EntityHandle barrel = Editor::PrefabService(assets).Place(world, second, at, {});
    ASSERT_TRUE(crate.IsValid() && barrel.IsValid());
    world.GetComponentForWrite<NavigationSurface>(crate)->AgentRadius = 2.0f;
    world.GetComponentForWrite<NavigationSurface>(barrel)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverride radius{Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"};
    const std::array<Scene::PrefabOverrideTarget, 2> targets{{{crate, radius}, {barrel, radius}}};
    Editor::ApplyPrefabOverridesAsOneStep(world, targets, &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const std::string applied = TextOf(m_File);
    ASSERT_NE(applied, before);
    ASSERT_NE(TextOf(second), before);
    const std::string pulled = TextOf(second) + "Transform.position = (0, 1, 0)\n";
    Write("Barrel.prefab", pulled);

    undo.Undo();
    EXPECT_EQ(TextOf(m_File), applied);
    EXPECT_EQ(TextOf(second), pulled);
    ASSERT_TRUE(undo.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *undo.GetRefusal();
    EXPECT_NE(refusal.Text.find("'Barrel.prefab' changed since this step."), std::string::npos) << refusal.Text;

    EXPECT_TRUE(undo.ReplayAnyway(refusal));
    EXPECT_EQ(TextOf(m_File), before);
    EXPECT_EQ(TextOf(second), before);
    undo.Redo();
    EXPECT_EQ(TextOf(m_File), applied);
    EXPECT_EQ(TextOf(second), pulled) << "the redo lost the change that the undo replaced";

    ChangeOnDisk(applied + "Transform.position = (0, 1, 0)\n");
    Write("Barrel.prefab", pulled + "Transform.scale = (2, 2, 2)\n");
    undo.Undo();
    ASSERT_TRUE(undo.GetRefusal());
    const std::string both = undo.GetRefusal()->Text;
    EXPECT_NE(both.find("changed since this step. Undo would take those changes away."), std::string::npos) << both;
}

// The library knows a prefab in a linked folder by the path through the link. The undo and the redo of an Apply reach
// the other instances there too.
TEST_F(PrefabPropagationTests, TheReplaysOfAnApplyReachTheInstancesOfAPrefabInALinkedFolder)
{
    using Components::NavigationSurface;
    const std::string before = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "NavigationSurface.AgentRadius = 1\n";
    const TestUtils::ScopedTempDir shared{TestUtils::MakeUniqueTempDirectory("ge_linked_prefabs")};
    const std::filesystem::path link = m_Folder / "Linked";
    ASSERT_TRUE(TestUtils::MakeFolderLink(link, shared.Path()));
    const std::filesystem::path file = Write("Linked/Barrel.prefab", before);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(file).IsOk());
    ECS::World world;
    Components::Transform at{};
    at.SetIdentity();
    const ECS::EntityHandle barrel = Editor::PrefabService(assets).Place(world, file, at, {});
    const ECS::EntityHandle other = Editor::PrefabService(assets).Place(world, file, at, {});
    ASSERT_TRUE(barrel.IsValid() && other.IsValid());
    world.GetComponentForWrite<NavigationSurface>(barrel)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget radius{barrel,
                                             {Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&radius, 1), &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    ASSERT_EQ(world.GetComponent<NavigationSurface>(other)->AgentRadius, 2.0f);

    EXPECT_TRUE(undo.Undo()) << undo.GetLastError();
    EXPECT_EQ(TextOf(file), before);
    EXPECT_EQ(world.GetComponent<NavigationSurface>(other)->AgentRadius, 1.0f);
    EXPECT_TRUE(undo.Redo()) << undo.GetLastError();
    EXPECT_EQ(world.GetComponent<NavigationSurface>(other)->AgentRadius, 2.0f);
    // The link goes first, so the removal of the tree never goes through it.
    EXPECT_TRUE(std::filesystem::remove(link));
}

// One Apply writes two prefabs, and then nobody can write one of them. The undo that takes a change of the other one
// away writes neither, and no file stays beside them. When both can be written again, the redo brings the change back.
TEST_F(PrefabPropagationTests, AnUndoThatCannotWriteOneOfTwoPrefabsWritesNeither)
{
    using Components::NavigationSurface;
    const std::string before = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "NavigationSurface.AgentRadius = 1\n";
    ChangeOnDisk(before);
    const std::filesystem::path second = Write("Barrel.prefab", before);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(second).IsOk());
    ECS::World world;
    Components::Transform at{};
    at.SetIdentity();
    const ECS::EntityHandle crate = Place(world);
    const ECS::EntityHandle barrel = Editor::PrefabService(assets).Place(world, second, at, {});
    ASSERT_TRUE(crate.IsValid() && barrel.IsValid());
    world.GetComponentForWrite<NavigationSurface>(crate)->AgentRadius = 2.0f;
    world.GetComponentForWrite<NavigationSurface>(barrel)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverride radius{Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"};
    const std::array<Scene::PrefabOverrideTarget, 2> targets{{{crate, radius}, {barrel, radius}}};
    Editor::ApplyPrefabOverridesAsOneStep(world, targets, &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const auto countFiles = [this]
    { return std::distance(std::filesystem::directory_iterator(m_Folder), std::filesystem::directory_iterator()); };
    const std::ptrdiff_t files = countFiles();

    // Each one in turn, so that the other one is written first in one of the two.
    for (const auto& [locked, changed] : {std::pair{m_File, second}, std::pair{second, m_File}})
    {
        SCOPED_TRACE(locked.filename().string());
        const std::string kept = TextOf(locked);
        const std::string pulled = TextOf(changed) + "Transform.position = (0, 1, 0)\n";
        Write(changed.filename().string(), pulled);
        undo.Undo();
        const std::optional<Editor::UndoRedoService::ReplayRefusal> asked = undo.GetRefusal();
        ASSERT_TRUE(asked);
        {
            const TestUtils::ScopedReadOnlyFile readOnly(locked);
            EXPECT_FALSE(undo.ReplayAnyway(*asked));
        }
        EXPECT_EQ(TextOf(locked), kept);
        EXPECT_EQ(TextOf(changed), pulled) << "the undo that failed took the change away";
        EXPECT_EQ(countFiles(), files) << "a file of the way back stayed";
        const std::optional<Editor::UndoRedoService::ReplayRefusal> refused = undo.GetRefusal();
        ASSERT_TRUE(refused);
        EXPECT_NE(refused->Text.find("Cannot write the prefab " + locked.filename().string()), std::string::npos)
            << refused->Text;

        undo.Undo();
        const std::optional<Editor::UndoRedoService::ReplayRefusal> again = undo.GetRefusal();
        ASSERT_TRUE(again);
        EXPECT_TRUE(undo.ReplayAnyway(*again));
        EXPECT_EQ(TextOf(locked), before);
        EXPECT_EQ(TextOf(changed), before);
        undo.Redo();
        EXPECT_EQ(TextOf(locked), kept);
        EXPECT_EQ(TextOf(changed), pulled) << "the redo lost the change that the undo replaced";
    }
}

// One Apply writes two prefabs, and a pull changes one of them. The undo can write neither the other one nor the pulled
// text again: other programs have both files open, or no disk has room for a long text. The pulled text stays on the
// disk, in the prefab or in a file that the notice names.
TEST_F(PrefabPropagationTests, AChangeStaysOnTheDiskWhenNeitherAnUndoNorItsWayBackCanWrite)
{
    using Components::NavigationSurface;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const std::string shortText = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                                  "NavigationSurface.AgentRadius = 1\n";
    std::string slats;
    for (int slat = 0; slat < 200; ++slat)
        slats += std::format("[entity id=\"slat{}\" parent=\"root\"]\n", slat);
    const std::string longText = shortText + slats;
    ECS::World world;
    Components::Transform at{};
    at.SetIdentity();

    // Each one in turn, so that the changed one is written first in one of the two.
    for (const bool isFirstChanged : {true, false})
    {
        SCOPED_TRACE(isFirstChanged);
        std::array<std::filesystem::path, 2> files;
        std::array<Scene::PrefabOverrideTarget, 2> targets;
        for (std::size_t file = 0; file < files.size(); ++file)
        {
            files[file] = Write(std::format("Crate{}{}.prefab", isFirstChanged ? "A" : "B", file),
                                (file == 0) == isFirstChanged ? shortText : longText);
            ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(files[file]).IsOk());
            const ECS::EntityHandle crate = Editor::PrefabService(assets).Place(world, files[file], at, {});
            ASSERT_TRUE(crate.IsValid());
            world.GetComponentForWrite<NavigationSurface>(crate)->AgentRadius = 2.0f;
            targets[file] = {crate, {Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"}};
        }
        const std::filesystem::path changed = files[isFirstChanged ? 0 : 1];
        const std::filesystem::path refused = files[isFirstChanged ? 1 : 0];
        Editor::UndoRedoService undo;
        Editor::ApplyPrefabOverridesAsOneStep(world, targets, &undo, nullptr, "Apply");
        ASSERT_EQ(undo.GetUndoCount(), 1u);
        const std::string applied = TextOf(refused);
        const std::string pulled = TextOf(changed) + slats;
        Write(PathToUtf8(changed.filename()), pulled);
        undo.Undo();
        const std::optional<Editor::UndoRedoService::ReplayRefusal> asked = undo.GetRefusal();
        ASSERT_TRUE(asked);

        {
#ifdef _WIN32
            // The changed one from the moment when the undo has written it. The tries of the other write last longer.
            const std::ifstream heldRefused(refused, std::ios::binary);
            std::ifstream heldChanged;
            const std::jthread holder(
                [&changed, &heldChanged, size = shortText.size()](const std::stop_token& stop)
                {
                    std::error_code ec;
                    while (!stop.stop_requested() && !heldChanged.is_open())
                        if (std::filesystem::file_size(changed, ec) == size)
                            heldChanged.open(changed, std::ios::binary);
                        else
                            std::this_thread::yield();
                });
#else
            const TestUtils::ScopedFileSizeLimit noLongTextFits(longText.size() / 2);
#endif
            EXPECT_FALSE(undo.ReplayAnyway(*asked));
        }
        EXPECT_EQ(TextOf(refused), applied);
        std::filesystem::path kept;
        for (const auto& entry : std::filesystem::directory_iterator(m_Folder))
            if (PathToUtf8(entry.path().filename()).starts_with(PathToUtf8(changed.filename())) &&
                TextOf(entry.path()) == pulled)
                kept = entry.path().lexically_normal();
        ASSERT_FALSE(kept.empty()) << "the change is on no disk";
        const std::optional<Editor::UndoRedoService::ReplayRefusal> told = undo.GetRefusal();
        ASSERT_TRUE(told);
        EXPECT_NE(told->Text.find("Cannot write the prefab " + PathToUtf8(refused.filename())), std::string::npos)
            << told->Text;
        if (kept != changed)
        {
            const std::string keptName = PathToUtf8(std::filesystem::canonical(kept));
            EXPECT_NE(told->Text.find("The old one is in " + keptName), std::string::npos) << told->Text;
            // As the notice says.
            std::filesystem::remove(changed);
            std::filesystem::rename(kept, changed);
        }

        undo.Undo();
        const std::optional<Editor::UndoRedoService::ReplayRefusal> again = undo.GetRefusal();
        ASSERT_TRUE(again) << "the step took the change for its own";
        EXPECT_TRUE(undo.ReplayAnyway(*again));
        EXPECT_EQ(TextOf(refused), longText);
        EXPECT_EQ(TextOf(changed), shortText);
        undo.Redo();
        EXPECT_EQ(TextOf(refused), applied);
        EXPECT_EQ(TextOf(changed), pulled);
    }
}

// A delete takes the prefab after an Apply. The undo makes it again only when the user wants that, and the redo finds
// the file that the undo made.
TEST_F(PrefabPropagationTests, AnUndoOfAnApplyAsksBeforeItMakesThePrefabAgain)
{
    using Components::NavigationSurface;
    const std::string before = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "NavigationSurface.AgentRadius = 1\n";
    ChangeOnDisk(before);
    ECS::World world;
    const ECS::EntityHandle crate = Place(world);
    ASSERT_TRUE(crate.IsValid());
    world.GetComponentForWrite<NavigationSurface>(crate)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget radius{crate,
                                             {Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&radius, 1), &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const std::string applied = TextOf(m_File);
    Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&EngineCore::GetInstance().GetAssetManager(), m_File);
    ASSERT_TRUE(std::filesystem::remove(m_File));

    EXPECT_FALSE(undo.Undo());
    EXPECT_FALSE(std::filesystem::exists(m_File));
    ASSERT_TRUE(undo.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *undo.GetRefusal();
    EXPECT_NE(refusal.Text.find("is gone. Undo would make it again."), std::string::npos) << refusal.Text;

    EXPECT_TRUE(undo.ReplayAnyway(refusal)) << undo.GetLastError();
    EXPECT_EQ(TextOf(m_File), before);
    EXPECT_TRUE(undo.Redo()) << undo.GetLastError();
    EXPECT_EQ(TextOf(m_File), applied);
}

// A pull takes an Apply out of the prefab again, and the editor has not read the file yet. The undo has nothing to
// write, and each instance shows what the file holds.
TEST_F(PrefabPropagationTests, AnUndoOfAnApplyThatFindsItsTextShowsItInEachInstance)
{
    using Components::NavigationSurface;
    const std::string before = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "NavigationSurface.AgentRadius = 1\n";
    ChangeOnDisk(before);
    ECS::World world;
    const ECS::EntityHandle crate = Place(world);
    const ECS::EntityHandle other = Place(world);
    ASSERT_TRUE(crate.IsValid() && other.IsValid());
    world.GetComponentForWrite<NavigationSurface>(crate)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget radius{crate,
                                             {Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&radius, 1), &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    ASSERT_EQ(world.GetComponent<NavigationSurface>(other)->AgentRadius, 2.0f);
    Write("Crate.prefab", before);

    EXPECT_TRUE(undo.Undo()) << undo.GetLastError();
    EXPECT_EQ(TextOf(m_File), before);
    EXPECT_EQ(world.GetComponent<NavigationSurface>(other)->AgentRadius, 1.0f);
    EXPECT_EQ(world.GetComponent<NavigationSurface>(crate)->AgentRadius, 2.0f) << "the undo gives the override back";
}

// One Apply writes two prefabs, and a delete takes one of them. Undo Anyway makes it again and then cannot write the
// other one, so it deletes the file again. The next undo asks again and reaches both.
TEST_F(PrefabPropagationTests, AnUndoOfAnApplyThatStopsHalfwayDeletesThePrefabThatItMade)
{
    using Components::NavigationSurface;
    const std::string before = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "NavigationSurface.AgentRadius = 1\n";
    ChangeOnDisk(before);
    // The undo writes the files in the order of the Apply, so it comes to Crate.prefab before this one.
    std::filesystem::create_directories(m_Folder / "Stores");
    const std::filesystem::path second = Write("Stores/Barrel.prefab", before);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(second).IsOk());
    ECS::World world;
    Components::Transform at{};
    at.SetIdentity();
    const ECS::EntityHandle crate = Place(world);
    const ECS::EntityHandle barrel = Editor::PrefabService(assets).Place(world, second, at, {});
    ASSERT_TRUE(crate.IsValid() && barrel.IsValid());
    world.GetComponentForWrite<NavigationSurface>(crate)->AgentRadius = 2.0f;
    world.GetComponentForWrite<NavigationSurface>(barrel)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverride radius{Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"};
    const std::array<Scene::PrefabOverrideTarget, 2> targets{{{crate, radius}, {barrel, radius}}};
    Editor::ApplyPrefabOverridesAsOneStep(world, targets, &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const std::string applied = TextOf(second);
    ASSERT_NE(applied, before);
    Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&assets, m_File);
    ASSERT_TRUE(std::filesystem::remove(m_File));

    EXPECT_FALSE(undo.Undo());
    ASSERT_TRUE(undo.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *undo.GetRefusal();
    {
        const TestUtils::ScopedReadOnlyFile readOnly(second);
        EXPECT_FALSE(undo.ReplayAnyway(refusal));
    }
    EXPECT_FALSE(std::filesystem::exists(m_File)) << "the undo that failed left the file that it made";
    EXPECT_EQ(TextOf(second), applied);

    EXPECT_FALSE(undo.Undo());
    const std::optional<Editor::UndoRedoService::ReplayRefusal> again = undo.GetRefusal();
    ASSERT_TRUE(again);
    EXPECT_TRUE(undo.ReplayAnyway(*again)) << undo.GetLastError();
    EXPECT_EQ(TextOf(m_File), before);
    EXPECT_EQ(TextOf(second), before);
    EXPECT_TRUE(undo.Redo()) << undo.GetLastError();
    EXPECT_EQ(TextOf(m_File), applied) << "the redo took the file for another one";
    EXPECT_EQ(TextOf(second), applied);
}

} // namespace GameEngine
