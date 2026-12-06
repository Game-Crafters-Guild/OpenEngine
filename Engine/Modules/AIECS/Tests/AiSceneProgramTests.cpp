// A scene names an agent's program of either kind by its stable id. A load takes a registered program, else it
// reserves a pending program that the engine's loader binds; the bind keeps a saved path that is still in the
// program. A scene keeps the agent's group, and the engine gives a state-tree agent its AiStateTree after a load.

#include "AIECS/AiEvent.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiOptionSetAsset.h"
#include "AIECS/Assets/AiOptionSetData.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiStateTree.h"
#include "AiRegistryTestAccess.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/AI/AiProgramLoader.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "TestTempDir.h"
#include "Types/FormatNumber.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint64 kSeed = 11;
constexpr uint16 kSavedOption = 1;
constexpr const char* kGuardTree = R"({ "root": { "id": 1, "name": "Guard", "tasks": ["SceneProgramTest.Hold"] } })";
// Idle holds until the Alarm event, then Alert holds. The states' indices are 0 (root), 1 (Idle) and 2 (Alert).
constexpr const char* kWatchTree = R"({ "root": { "id": 1, "name": "Watch", "children": [
    { "id": 2, "name": "Idle", "tasks": ["SceneProgramTest.Hold"],
      "transitions": [ { "to": 3, "on": "event", "event": "SceneProgramTest.Alarm" } ] },
    { "id": 3, "name": "Alert", "tasks": ["SceneProgramTest.Hold"] } ] } })";
constexpr uint16 kIdle = 1;
constexpr uint16 kAlert = 2;

std::atomic<uint32> g_Enters{0};
uint16 g_AlarmType = 0;

void EnterHold(AIECS::AiTaskContext&)
{
    ++g_Enters;
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

// The scene schemas find programs in the global registry, so the test registers there once.
void RegisterOnce()
{
    static const bool registered = []
    {
        AIECS::AiRegistry::Get().RegisterTask({.Enter = &EnterHold, .Tick = &TickHold, .Name = "SceneProgramTest.Hold"});
        g_AlarmType = AIECS::AiRegistry::Get().RegisterEventType("SceneProgramTest.Alarm");
        return true;
    }();
    (void)registered;
}

// `count` options that each hold; option i scores 0.2 + 0.7 * i, so the last option wins.
AIECS::AiOptionSetData MakeOptions(uint16 count, const GUID& stableId)
{
    AIECS::AiOptionSetData data;
    data.TaskNames = {"SceneProgramTest.Hold"};
    for (uint16 option = 0; option < count; ++option)
        data.Options.Options.push_back({.Weight = 0.2f + 0.7f * static_cast<float32>(option), .Action = 0});
    data.StableId = stableId;
    return data;
}

// The option-set asset `assetId` with the options of MakeOptions(count), loaded from its text.
SharedPtr<const AIECS::AiOptionSetAsset> MakeOptionsAsset(uint16 count, const GUID& assetId)
{
    std::string text = R"({ "options": [)";
    for (uint16 option = 0; option < count; ++option)
    {
        text += option == 0 ? "" : ",";
        text += R"({ "task": "SceneProgramTest.Hold", "considerations": [], "weight": )" +
                FormatFloat(0.2f + 0.7f * static_cast<float32>(option)) + " }";
    }
    text += "] }";
    auto asset = std::make_shared<AIECS::AiOptionSetAsset>(assetId, std::filesystem::path("scene-program.aioptions"));
    EXPECT_TRUE(asset->LoadFromData(std::span(reinterpret_cast<const uint8*>(text.data()), text.size()))) << text;
    return asset;
}

// Compiles the state tree `text` into the global registry, with the stable id `stableId`.
uint16 CompileTree(const char* text, const GUID& stableId)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    data.StableId = stableId;
    return AIECS::AiRegistry::Get().CompileStateTree(data);
}

// Answers for the AI program assets that the test adds, as the asset system does for a project's files.
class ProgramAssets final : public Scene::ISceneAssetResolver
{
  public:
    void Add(const GUID& guid, AssetType type) { m_Assets.emplace_back(guid, type); }
    // A scene that names `alias` gets `current`, as for an asset whose GUID the asset database retired.
    void AddAlias(const GUID& alias, const GUID& current) { m_Aliases.emplace_back(alias, current); }

    std::filesystem::path GetAssetRoot() const override { return {}; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {}; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
    {
        return authoredPath;
    }
    GUID ResolveGuid(const GUID& guid) const override
    {
        for (const auto& [alias, current] : m_Aliases)
        {
            if (alias == guid)
                return current;
        }
        return guid;
    }
    GUID GetOrCreateAssetGuid(const std::filesystem::path&) override { return GUID::Null(); }
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& outPath, AssetType& outType) const override
    {
        for (const auto& [asset, type] : m_Assets)
        {
            if (asset != guid)
                continue;
            outPath = guid.ToString();
            outType = type;
            return true;
        }
        return false;
    }
    bool TryGetGuidAndType(const std::filesystem::path&, GUID&, AssetType&) const override { return false; }

  private:
    std::vector<std::pair<GUID, AssetType>> m_Assets;
    std::vector<std::pair<GUID, GUID>> m_Aliases;
};

ECS::EntityHandle CreateNamed(ECS::World& world, std::string_view text)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeName(text));
    return entity;
}

ECS::EntityHandle CreateAgent(ECS::World& world, uint16 program, ECS::EntityHandle group = {})
{
    const ECS::EntityHandle entity = CreateNamed(world, "Agent");
    world.AddComponentImmediate(entity, Components::AiAgent{.Program = program, .Group = group});
    return entity;
}

ECS::EntityHandle FindNamed(ECS::World& world, std::string_view text)
{
    ECS::EntityHandle found;
    world.Query<ECS::Read<Components::Name>>().Each(
        [&found, text](ECS::EntityHandle entity, const Components::Name& name)
        {
            if (name.View() == text)
                found = entity;
        });
    return found;
}

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

void WriteText(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
}

class AiSceneProgramTests : public testing::Test
{
  protected:
    void SetUp() override
    {
        RegisterOnce();
        g_Enters = 0;
    }

    // Saves one agent that runs option kSavedOption of a two-option program. The scene then names the program by
    // `assetId`, which no registered program has: the load is a cold load of the asset.
    std::filesystem::path SaveAgentOnSavedOption(const GUID& assetId)
    {
        const GUID savedId = GUID::Generate();
        const uint16 program = AIECS::AiRegistry::Get().CompileProgram(MakeOptions(2, savedId));
        EXPECT_NE(program, Components::AiAgent::kNoProgram);
        AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), kSeed);
        const ECS::EntityHandle agent = CreateAgent(saved.GetWorld(), program);
        saved.Step(2);
        EXPECT_EQ(saved.GetWorld().GetComponent<Components::AiAgent>(agent)->ActivePath[0], kSavedOption);

        const std::filesystem::path path = m_Directory.Path() / "saved.scene";
        Scene::SceneWriteOptions options;
        options.writeSimulationTick = true;
        EXPECT_TRUE(Scene::WriteSceneFile(saved.GetWorld(), path, options));
        std::string text = ReadText(path);
        const std::string from = savedId.ToString();
        for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at))
            text.replace(at, from.size(), assetId.ToString());
        WriteText(path, text);
        return path;
    }

    // Loads the scene with an asset system that has an option-set asset with the GUID `assetId`.
    void LoadWithOptionSetAsset(ECS::World& world, const std::filesystem::path& path, const GUID& assetId)
    {
        ProgramAssets assets;
        assets.Add(assetId, AssetType::AiOptionSet);
        Scene::SceneReadOptions options;
        options.AssetResolver = &assets;
        const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, path, options);
        ASSERT_TRUE(result) << result.Error->message;
    }

    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("AiSceneProgramTests")};
};

} // namespace

// A game save names a state-tree agent's program by its stable id and keeps its active path by the states' ids. A
// load finds the program, and the agent runs it with no code that adds AiStateTree.
TEST_F(AiSceneProgramTests, AStateTreeAgentDecidesAfterASaveAndLoad)
{
    const GUID stableId = GUID::Generate();
    const uint16 program = CompileTree(kGuardTree, stableId);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);

    AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(saved.GetWorld(), program);
    saved.Step();
    ASSERT_EQ(saved.GetWorld().GetComponent<Components::AiAgent>(agent)->PathProgram, program);
    const std::filesystem::path path = m_Directory.Path() / "saved.scene";
    Scene::SceneWriteOptions gameSave;
    gameSave.writeSimulationTick = true;
    ASSERT_TRUE(Scene::WriteSceneFile(saved.GetWorld(), path, gameSave));
    const std::string text = ReadText(path);
    EXPECT_NE(text.find("AiAgent.program = \"" + stableId.ToString() + "\""), std::string::npos);
    EXPECT_EQ(text.find("AiAgent.activePath"), std::string::npos);
    EXPECT_NE(text.find("AiStateTree.path = [(1, "), std::string::npos) << text;

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = loaded.GetWorld();
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, path);
    ASSERT_TRUE(result) << result.Error->message;
    const ECS::EntityHandle loadedAgent = FindNamed(world, "Agent");
    ASSERT_TRUE(loadedAgent.IsValid());
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(loadedAgent)->Program, program);
    // The saved agent decided at AI tick 0, so its next decision is at AI tick 1.
    loaded.Step(2);
    const Components::AiAgent& running = *world.GetComponent<Components::AiAgent>(loadedAgent);
    EXPECT_EQ(running.PathProgram, program);
    EXPECT_EQ(running.PathDepth, 1u);
}

// A save keeps the agent's group as a reference to the group entity. After a load, an event to the group reaches
// the agent.
TEST_F(AiSceneProgramTests, TheGroupSurvivesASaveAndLoadAndAGroupEventReachesTheAgent)
{
    const uint16 program = CompileTree(kWatchTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), kSeed);
    CreateAgent(saved.GetWorld(), program, CreateNamed(saved.GetWorld(), "Camp"));
    const std::filesystem::path path = m_Directory.Path() / "saved.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(saved.GetWorld(), path, Scene::SceneWriteOptions{}));
    EXPECT_NE(ReadText(path).find("AiAgent.group = "), std::string::npos);

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = loaded.GetWorld();
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, path);
    ASSERT_TRUE(result) << result.Error->message;
    const ECS::EntityHandle camp = FindNamed(world, "Camp");
    const ECS::EntityHandle agent = FindNamed(world, "Agent");
    ASSERT_TRUE(camp.IsValid());
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->Group, camp);
    loaded.Step();
    ASSERT_EQ(world.GetComponent<Components::AiAgent>(agent)->ActivePath[1], kIdle);

    AIECS::PostAiEvent(world, {.Type = g_AlarmType, .Target = camp});
    loaded.Step();
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->ActivePath[1], kAlert);
}

// Play enter takes a world snapshot, and Play exit restores it. The restored agent keeps its program and its
// group, and decides again with no code that adds AiStateTree.
TEST_F(AiSceneProgramTests, AStateTreeAgentDecidesAfterAPlaySnapshotRestore)
{
    const uint16 program = CompileTree(kGuardTree, GUID::Generate());
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle camp = CreateNamed(world, "Camp");
    const ECS::EntityHandle agent = CreateAgent(world, program, camp);
    const std::vector<uint8_t> snapshot = world.SerializeWorld();
    test.Step(3);

    world.DeserializeWorld(snapshot);
    world.ProcessCommands();
    // No run state crosses the restore: the agent starts again from its program.
    ASSERT_EQ(world.GetComponent<Components::AiStateTree>(agent), nullptr);
    ASSERT_EQ(world.GetComponent<Components::AiAgent>(agent)->PathDepth, 0u);
    test.Step();
    const Components::AiAgent& running = *world.GetComponent<Components::AiAgent>(agent);
    EXPECT_EQ(running.Group, camp);
    EXPECT_EQ(running.PathProgram, program);
    EXPECT_EQ(running.PathDepth, 1u);
}

// A change of the program to another state tree at run time exits the old path, and the new tree starts at its
// root.
TEST_F(AiSceneProgramTests, AProgramChangeAtRunTimeStartsTheNewTreeAtItsRoot)
{
    const uint16 guard = CompileTree(kGuardTree, GUID::Generate());
    const uint16 watch = CompileTree(kWatchTree, GUID::Generate());
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = CreateAgent(world, guard);
    test.Step(2);
    ASSERT_EQ(world.GetComponent<Components::AiAgent>(agent)->PathProgram, guard);
    g_Enters = 0;

    world.GetComponentForWrite<Components::AiAgent>(agent)->Program = watch;
    test.Step();
    const Components::AiAgent& running = *world.GetComponent<Components::AiAgent>(agent);
    EXPECT_EQ(running.PathProgram, watch);
    EXPECT_EQ(running.PathDepth, 2u);
    EXPECT_EQ(running.ActivePath[1], kIdle);
    EXPECT_EQ(g_Enters.load(), 1u);
}

// An agent with a utility program or with no program has no AiStateTree.
TEST_F(AiSceneProgramTests, AUtilityAgentHasNoStateTree)
{
    const uint16 program = AIECS::AiRegistry::Get().CompileProgram(MakeOptions(2, GUID::Generate()));
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = CreateAgent(world, program);
    const ECS::EntityHandle idle = CreateAgent(world, Components::AiAgent::kNoProgram);
    test.Step(2);
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->PathProgram, program);
    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(agent), nullptr);
    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(idle), nullptr);
}

// An agent whose program changes from a state tree to a utility program exits the tree's path, then loses its
// AiStateTree.
TEST_F(AiSceneProgramTests, AnAgentMovedToAUtilityProgramLosesItsStateTree)
{
    const uint16 tree = CompileTree(kGuardTree, GUID::Generate());
    const uint16 utility = AIECS::AiRegistry::Get().CompileProgram(MakeOptions(2, GUID::Generate()));
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = CreateAgent(world, tree);
    test.Step();
    ASSERT_NE(world.GetComponent<Components::AiStateTree>(agent), nullptr);

    world.GetComponentForWrite<Components::AiAgent>(agent)->Program = utility;
    test.Step(2);
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->PathProgram, utility);
    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(agent), nullptr);
}

// While the asset of a cold load is not bound, the agent keeps its saved active option and does not decide. The
// bind keeps the option, which is still in the program, and the agent runs it with no new Enter.
TEST_F(AiSceneProgramTests, AColdLoadKeepsTheSavedOptionWhenTheAssetBindsLater)
{
    const GUID assetId = GUID::Generate();
    const std::filesystem::path path = SaveAgentOnSavedOption(assetId);
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    AIECS::AiTestWorld loaded(registry, kSeed);
    ECS::World& world = loaded.GetWorld();
    LoadWithOptionSetAsset(world, path, assetId);
    const ECS::EntityHandle agent = FindNamed(world, "Agent");
    const uint16 program = world.GetComponent<Components::AiAgent>(agent)->Program;
    ASSERT_TRUE(registry.IsProgramPending(program));
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->PathProgram, program);

    loaded.Step();
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(agent)->ActivePath[0], kSavedOption);

    ASSERT_TRUE(AIECS::AiRegistryTestAccess::BindProgram(registry, program, MakeOptionsAsset(2, assetId)));
    g_Enters = 0;
    loaded.Step(2);
    const Components::AiAgent& running = *world.GetComponent<Components::AiAgent>(agent);
    EXPECT_FALSE(registry.IsProgramPending(program));
    EXPECT_EQ(running.PathProgram, program);
    EXPECT_EQ(running.PathDepth, 1u);
    EXPECT_EQ(running.ActivePath[0], kSavedOption);
    EXPECT_EQ(g_Enters.load(), 0u);
}

// A bound program with fewer options than the saved active option needs: the next AI tick clears the path before
// the decision, with one warning that names the agent and the program, and the agent chooses again.
TEST_F(AiSceneProgramTests, AnOptionOutsideTheBoundProgramIsClearedWithOneWarning)
{
    const GUID assetId = GUID::Generate();
    const std::filesystem::path path = SaveAgentOnSavedOption(assetId);
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    AIECS::AiTestWorld loaded(registry, kSeed);
    ECS::World& world = loaded.GetWorld();
    LoadWithOptionSetAsset(world, path, assetId);
    const ECS::EntityHandle agent = FindNamed(world, "Agent");
    const uint16 program = world.GetComponent<Components::AiAgent>(agent)->Program;
    ASSERT_TRUE(registry.IsProgramPending(program));
    ASSERT_EQ(world.GetComponent<Components::AiAgent>(agent)->ActivePath[0], kSavedOption);

    ASSERT_TRUE(AIECS::AiRegistryTestAccess::BindProgram(registry, program, MakeOptionsAsset(1, assetId)));
    g_Enters = 0;
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        loaded.Step(2);
        Logger::Log::Flush();
    }
    const std::string warning = "AiAgent of entity " + agent.ToString() + ": the active option " +
                                std::to_string(kSavedOption) + " is not an option of program " +
                                std::to_string(program);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, warning), 1u);
    const Components::AiAgent& running = *world.GetComponent<Components::AiAgent>(agent);
    EXPECT_EQ(running.ActivePath[0], 0u);
    EXPECT_EQ(g_Enters.load(), 1u);
}

// The log says what a pending program waits for, once.
TEST_F(AiSceneProgramTests, APendingProgramLogsTheAssetItWaitsFor)
{
    const GUID assetId = GUID::Generate();
    const std::filesystem::path path = SaveAgentOnSavedOption(assetId);
    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    LoadWithOptionSetAsset(loaded.GetWorld(), path, assetId);
    const uint16 program =
        loaded.GetWorld().GetComponent<Components::AiAgent>(FindNamed(loaded.GetWorld(), "Agent"))->Program;

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        loaded.Step(3);
        Logger::Log::Flush();
    }
    const std::string line = "program " + std::to_string(program) + " waits for the AI program asset " +
                             assetId.ToString() + " to load";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, line), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "that its module removed"), 0u);
}

// A program that a game builds in code with a fixed GUID resolves from the registry before the asset system is
// asked, also when an asset has that GUID too.
TEST_F(AiSceneProgramTests, ACodeBuiltProgramWithAFixedGuidResolvesFromTheRegistryFirst)
{
    const GUID fixedId = GUID::Generate();
    const uint16 program = AIECS::AiRegistry::Get().CompileProgram(MakeOptions(2, fixedId));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld saved(AIECS::AiRegistry::Get(), kSeed);
    CreateAgent(saved.GetWorld(), program);
    const std::filesystem::path path = m_Directory.Path() / "saved.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(saved.GetWorld(), path, Scene::SceneWriteOptions{}));

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    LoadWithOptionSetAsset(loaded.GetWorld(), path, fixedId);
    EXPECT_EQ(loaded.GetWorld().GetComponent<Components::AiAgent>(FindNamed(loaded.GetWorld(), "Agent"))->Program, program);
}

// The engine's loader loads the asset of a pending program, binds it with no wait, and the agent decides at the
// next AI tick.
TEST_F(AiSceneProgramTests, TheLoaderBindsAPendingProgramWhenItsAssetIsReady)
{
    const std::filesystem::path file = m_Directory.Path() / "guard.scribe";
    WriteText(file, kGuardTree);
    const GUID assetId = GUID::Generate();
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(assetId, file);
    ASSERT_TRUE(asset->Load());
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    assets.RegisterLoadedAsset(assetId, asset);

    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    const uint16 program = AIECS::AiRegistryTestAccess::ReserveProgram(registry, assetId, AssetType::AiStateTree);
    ASSERT_TRUE(registry.IsProgramPending(program));
    AIECS::AiTestWorld test(registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = CreateAgent(world, program);

    // The engine calls Update once per frame, before the systems run.
    AIECS::AiProgramLoader loader(registry, assets);
    loader.Update();
    EXPECT_FALSE(registry.IsProgramPending(program));
    test.Step();
    const Components::AiAgent& running = *world.GetComponent<Components::AiAgent>(agent);
    EXPECT_EQ(running.PathProgram, program);
    EXPECT_EQ(running.PathDepth, 1u);
    assets.Shutdown();
}

// A scene that names a retired GUID of the asset gets the program of its current GUID, and the save writes the
// current GUID.
TEST_F(AiSceneProgramTests, AScenePassesTheProgramGuidThroughTheResolver)
{
    const GUID retiredId = GUID::Generate();
    const GUID currentId = GUID::Generate();
    const std::filesystem::path path = m_Directory.Path() / "retired.scene";
    WriteText(path, "[scene name=\"Retired\" version=1]\n\n[entity id=\"e_agent\"]\nName.value = \"Agent\"\n"
                    "AiAgent.program = \"" + retiredId.ToString() + "\"\n");
    ProgramAssets assets;
    assets.Add(currentId, AssetType::AiStateTree);
    assets.AddAlias(retiredId, currentId);
    Scene::SceneReadOptions options;
    options.AssetResolver = &assets;
    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded.GetWorld(), path, options);
    ASSERT_TRUE(result) << result.Error->message;

    const Components::AiAgent* agent =
        loaded.GetWorld().GetComponent<Components::AiAgent>(FindNamed(loaded.GetWorld(), "Agent"));
    ASSERT_NE(agent, nullptr);
    const uint16 program = agent->Program;
    EXPECT_EQ(AIECS::AiRegistry::Get().GetStableId(program), currentId);
    const std::filesystem::path saved = m_Directory.Path() / "saved.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(loaded.GetWorld(), saved, Scene::SceneWriteOptions{}));
    EXPECT_NE(ReadText(saved).find("AiAgent.program = \"" + currentId.ToString() + "\""), std::string::npos);
}

// A pathProgram line that names a state-tree program is refused: the AiStateTree lines keep a state-tree path.
TEST_F(AiSceneProgramTests, APathProgramLineThatNamesAStateTreeProgramIsRefused)
{
    AIECS::AiStateTreeData data;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiStateTree(kGuardTree, data, error)) << error;
    data.StableId = GUID::Generate();
    ASSERT_NE(AIECS::AiRegistry::Get().CompileStateTree(data), Components::AiAgent::kNoProgram);

    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("AiAgent");
    ASSERT_NE(schema, nullptr);
    AIECS::AiTestWorld world(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(world.GetWorld(), Components::AiAgent::kNoProgram);
    Scene::SceneReadContext context{};
    EXPECT_FALSE(schema->ApplyProperty(world.GetWorld(), agent, context, "pathprogram",
                                       "\"" + data.StableId.ToString() + "\"", &error));
    EXPECT_NE(error.find("names a state-tree program"), std::string::npos) << error;
}

TEST_F(AiSceneProgramTests, ActivePathAcceptsNegativeZeroAsStateZeroAndRefusesOtherFloats)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("AiAgent");
    ASSERT_NE(schema, nullptr);
    AIECS::AiTestWorld world(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(world.GetWorld(), Components::AiAgent::kNoProgram);
    Scene::SceneReadContext context{};
    std::string error;

    ASSERT_TRUE(schema->ApplyProperty(world.GetWorld(), agent, context, "activepath", "[-0, 2]", &error)) << error;
    const auto* comp = world.GetWorld().GetComponent<Components::AiAgent>(agent);
    ASSERT_NE(comp, nullptr);
    EXPECT_EQ(comp->PathDepth, 2u);
    EXPECT_EQ(comp->ActivePath[0], 0u);
    EXPECT_EQ(comp->ActivePath[1], 2u);

    for (const char* refused : {"[0.0]", "[1.0]", "[nan]", "[inf]"})
    {
        error.clear();
        EXPECT_FALSE(schema->ApplyProperty(world.GetWorld(), agent, context, "activepath", refused, &error)) << refused;
        EXPECT_FALSE(error.empty()) << refused;
    }
}
