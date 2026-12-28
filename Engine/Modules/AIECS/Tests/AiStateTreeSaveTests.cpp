// A game save keeps the active states of a state-tree agent: a load continues the path with no enter function,
// and the trace after the load equals the trace of the run that was never saved. A program that changed since the
// save keeps the part of the path that still matches it.

#include "AIECS/AiRegistry.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCells.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiPathTrace.h"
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
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint64 kSeed = 23;
constexpr uint16 kCountCell = 0;
constexpr uint16 kEnterCell = 1;
constexpr uint32 kComparedTicks = 16;

// Walk runs two Count tasks in sequence and repeats once; Rest holds for 4 ticks, then the root starts again.
// The states' indices are 0 (root), 1 (Walk) and 2 (Rest).
constexpr const char* kPatrolTree = R"({ "root": { "id": 1, "name": "Patrol", "policy": "sequence", "children": [
    { "id": 2, "name": "Walk", "tasks": ["StateTreeSave.Count", "StateTreeSave.Count"],
      "modifiers": [ { "kind": "repeat", "count": 1 } ] },
    { "id": 3, "name": "Rest", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 4 } ] } ] } })";
// Walk is gone: March (id 5) takes its place.
constexpr const char* kPatrolWithoutWalk = R"({ "root": { "id": 1, "name": "Patrol", "policy": "sequence", "children": [
    { "id": 5, "name": "March", "tasks": ["StateTreeSave.Hold"] },
    { "id": 3, "name": "Rest", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 4 } ] } ] } })";
// Walk keeps its id and runs other tasks.
constexpr const char* kPatrolWithOtherWalkTasks = R"({ "root": { "id": 1, "name": "Patrol", "policy": "sequence", "children": [
    { "id": 2, "name": "Walk", "tasks": ["StateTreeSave.Hold"] },
    { "id": 3, "name": "Rest", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 4 } ] } ] } })";
// Walk keeps its id, its join, its task count and its repeat, and runs another task.
constexpr const char* kPatrolWithOtherWalkTasksOfTheSameCount = R"({ "root": { "id": 1, "name": "Patrol",
  "policy": "sequence", "children": [
    { "id": 2, "name": "Walk", "tasks": ["StateTreeSave.Hold", "StateTreeSave.Hold"],
      "modifiers": [ { "kind": "repeat", "count": 1 } ] },
    { "id": 3, "name": "Rest", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 4 } ] } ] } })";
// The root has another id.
constexpr const char* kPatrolWithOtherRoot = R"({ "root": { "id": 9, "name": "Patrol", "policy": "sequence", "children": [
    { "id": 2, "name": "Walk", "tasks": ["StateTreeSave.Count", "StateTreeSave.Count"],
      "modifiers": [ { "kind": "repeat", "count": 1 } ] } ] } })";
// Strike succeeds at once and cools down for 10 ticks; Wait holds for 2 ticks, then the root chooses again.
constexpr const char* kCampTree = R"({ "root": { "id": 1, "name": "Camp", "children": [
    { "id": 2, "name": "Strike", "tasks": ["StateTreeSave.Quick"],
      "modifiers": [ { "kind": "cooldown", "ticks": 10 } ],
      "transitions": [ { "to": 3, "on": "completion" } ] },
    { "id": 3, "name": "Wait", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 2 } ] } ] } })";
// The camp with one more cooldown state after Wait: the cooldown slots and their cells move.
constexpr const char* kCampWithGuard = R"({ "root": { "id": 1, "name": "Camp", "children": [
    { "id": 2, "name": "Strike", "tasks": ["StateTreeSave.Quick"],
      "modifiers": [ { "kind": "cooldown", "ticks": 10 } ],
      "transitions": [ { "to": 3, "on": "completion" } ] },
    { "id": 3, "name": "Wait", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 2 } ] },
    { "id": 4, "name": "Guard", "tasks": ["StateTreeSave.Hold"],
      "modifiers": [ { "kind": "cooldown", "ticks": 5 } ] } ] } })";
// The camp with Strike under another id: one cooldown slot, held by another state.
constexpr const char* kCampWithOtherStrike = R"({ "root": { "id": 1, "name": "Camp", "children": [
    { "id": 5, "name": "Strike", "tasks": ["StateTreeSave.Quick"],
      "modifiers": [ { "kind": "cooldown", "ticks": 10 } ],
      "transitions": [ { "to": 3, "on": "completion" } ] },
    { "id": 3, "name": "Wait", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 2 } ] } ] } })";
// Walk repeats by its first repeat modifier (3 more runs); the second one (1) does not count.
constexpr const char* kPatrolWithTwoRepeats = R"({ "root": { "id": 1, "name": "Patrol", "policy": "sequence",
  "children": [
    { "id": 2, "name": "Walk", "tasks": ["StateTreeSave.Count", "StateTreeSave.Count"],
      "modifiers": [ { "kind": "repeat", "count": 3 }, { "kind": "repeat", "count": 1 } ] },
    { "id": 3, "name": "Rest", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 4 } ] } ] } })";
// Look runs Once and Count side by side and succeeds when both succeed; Once succeeds on its first tick and fails on
// any later tick, so a Once that ticks again after a load fails Look.
constexpr const char* kScoutTree = R"({ "root": { "id": 1, "name": "Scout", "policy": "sequence", "children": [
    { "id": 2, "name": "Look", "join": "all", "tasks": ["StateTreeSave.Once", "StateTreeSave.Count"] },
    { "id": 3, "name": "Rest", "tasks": ["StateTreeSave.Hold"],
      "transitions": [ { "to": 1, "on": "timeout", "ticks": 4 } ] } ] } })";
constexpr uint16 kOnceCell = 3;
// Cells 2 and 3 hold the entity that the agent hunts.
constexpr uint16 kPreyCell = 2;
constexpr const char* kHuntTree =
    R"({ "entityCells": [2], "root": { "id": 1, "name": "Hunt", "tasks": ["StateTreeSave.Hold"] } })";
// The root runs Tally, which counts its ticks in its one cell of task memory: the last cell of the agent.
constexpr const char* kTallyTree = R"({ "root": { "id": 1, "name": "Tally", "tasks": ["StateTreeSave.Tally"] } })";

std::atomic<uint32> g_Enters{0};

// Counts its enters in the agent's cells, so each world keeps its own count.
void EnterCount(AIECS::AiTaskContext& context)
{
    ++g_Enters;
    ++context.GetCells()[kEnterCell];
}

// Succeeds on every third tick of the agent; the count lives in the agent's cells, so a save keeps it.
AIECS::AiTaskStatus TickCount(AIECS::AiTaskContext& context)
{
    return ++context.GetCells()[kCountCell] % 3 == 0 ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running;
}

void EnterHold(AIECS::AiTaskContext&)
{
    ++g_Enters;
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickQuick(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Succeeded;
}

void EnterOnce(AIECS::AiTaskContext& context)
{
    context.GetCells()[kOnceCell] = 0;
}

AIECS::AiTaskStatus TickOnce(AIECS::AiTaskContext& context)
{
    return ++context.GetCells()[kOnceCell] == 1 ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Failed;
}

AIECS::AiTaskStatus TickTally(AIECS::AiTaskContext& context)
{
    ++context.GetMemory()[0];
    return AIECS::AiTaskStatus::Running;
}

// The scene schemas find programs in the global registry, so the test registers there once.
void RegisterOnce()
{
    static const bool registered = []
    {
        AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
        registry.RegisterTask({.Enter = &EnterCount, .Tick = &TickCount, .Name = "StateTreeSave.Count"});
        registry.RegisterTask({.Enter = &EnterHold, .Tick = &TickHold, .Name = "StateTreeSave.Hold"});
        registry.RegisterTask({.Tick = &TickQuick, .Name = "StateTreeSave.Quick"});
        registry.RegisterTask({.Enter = &EnterOnce, .Tick = &TickOnce, .Name = "StateTreeSave.Once"});
        registry.RegisterTask({.Tick = &TickTally, .Name = "StateTreeSave.Tally", .MemoryCells = 1});
        return true;
    }();
    (void)registered;
}

uint16 CompileTree(const char* text, const GUID& stableId)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    data.StableId = stableId;
    return AIECS::AiRegistry::Get().CompileStateTree(data);
}

ECS::EntityHandle CreateNamed(ECS::World& world, std::string_view text)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeName(text));
    return entity;
}

ECS::EntityHandle CreateAgent(ECS::World& world, uint16 program)
{
    const ECS::EntityHandle agent = CreateNamed(world, "Agent");
    world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
    world.AddComponentImmediate(agent, Components::AiCellsSmall{});
    return agent;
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

// The lines of a save that hold the run state of a state-tree agent.
std::vector<std::string> StateTreeLines(const std::filesystem::path& path)
{
    std::vector<std::string> lines;
    std::istringstream text(ReadText(path));
    for (std::string line; std::getline(text, line);)
    {
        if (line.starts_with("AiStateTree."))
            lines.push_back(line);
    }
    return lines;
}

// Gives the agents of the save the program `to` in the place of `from`.
void NameAnotherProgram(const std::filesystem::path& path, const GUID& from, const GUID& to)
{
    std::string text = ReadText(path);
    const std::string old = from.ToString();
    for (size_t at = text.find(old); at != std::string::npos; at = text.find(old, at))
        text.replace(at, old.size(), to.ToString());
    WriteText(path, text);
}

// Sets field `field` of the saved frame of state `stateId` in the AiStateTree.path line of the save to `value`. The
// fields are (state id, task key, entered tick, task cursor, done tasks, repeats left).
void SetSavedFrameField(const std::filesystem::path& path, uint32 stateId, size_t field, std::string_view value)
{
    std::string text = ReadText(path);
    const size_t line = text.find("AiStateTree.path = ");
    ASSERT_NE(line, std::string::npos);
    const size_t frame = text.find("(" + std::to_string(stateId) + ", ", line);
    ASSERT_NE(frame, std::string::npos);
    size_t begin = frame + 1;
    for (size_t skipped = 0; skipped < field; ++skipped)
        begin = text.find(", ", begin) + 2;
    const size_t end = text.find_first_of(",)", begin);
    text.replace(begin, end - begin, value);
    WriteText(path, text);
}

// Answers for one state-tree program asset, as the asset system does for a project's file.
class StateTreeAsset final : public Scene::ISceneAssetResolver
{
  public:
    explicit StateTreeAsset(const GUID& asset) : m_Asset(asset) {}

    std::filesystem::path GetAssetRoot() const override { return {}; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {}; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
    {
        return authoredPath;
    }
    GUID ResolveGuid(const GUID& guid) const override { return guid; }
    GUID GetOrCreateAssetGuid(const std::filesystem::path&) override { return GUID::Null(); }
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& outPath, AssetType& outType) const override
    {
        if (guid != m_Asset)
            return false;
        outPath = guid.ToString();
        outType = AssetType::AiStateTree;
        return true;
    }
    bool TryGetGuidAndType(const std::filesystem::path&, GUID&, AssetType&) const override { return false; }

  private:
    GUID m_Asset;
};

// True when the two traces hold the same records, compared byte for byte.
bool SamePathTrace(const Components::AiPathTrace& left, const Components::AiPathTrace& right)
{
    return left.Count == right.Count &&
           std::memcmp(left.Records.data(), right.Records.data(), sizeof(left.Records)) == 0;
}

std::span<const uint32> CellsOf(ECS::World& world, ECS::EntityHandle agent)
{
    return world.GetComponent<Components::AiCellsSmall>(agent)->Values;
}

class AiStateTreeSaveTests : public testing::Test
{
  protected:
    void SetUp() override
    {
        RegisterOnce();
        g_Enters = 0;
    }

    // Writes the world as a game save does.
    std::filesystem::path Save(ECS::World& world)
    {
        const std::filesystem::path path = m_Directory.Path() / "saved.scene";
        Scene::SceneWriteOptions options;
        options.writeSimulationTick = true;
        EXPECT_TRUE(Scene::WriteSceneFile(world, path, options));
        return path;
    }

    // Loads the save into `test`'s cleared world, sets the AI seed again, and returns the loaded agent.
    ECS::EntityHandle Load(AIECS::AiTestWorld& test, const std::filesystem::path& path,
                           const Scene::SceneReadOptions& options = {})
    {
        ECS::World& world = test.GetWorld();
        const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, path, options);
        EXPECT_TRUE(result) << result.Error->message;
        Components::AiClock clock;
        clock.Seed = kSeed;
        world.SetSingleton(clock);
        return FindNamed(world, "Agent");
    }

    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("AiStateTreeSaveTests")};
};

} // namespace

// A save in the middle of a sequence loads into the same states with their timers and task progress. The first
// step after the load enters no task, and the trace after the load equals the trace of the run that was never
// saved.
TEST_F(AiStateTreeSaveTests, ALoadContinuesThePathAndTheTraceEqualsTheRunThatWasNeverSaved)
{
    const uint16 program = CompileTree(kPatrolTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    // Walk runs its second task, and the sequence of the root is in its first child.
    const Components::AiStateTree& tree = *unsaved.GetWorld().GetComponent<Components::AiStateTree>(agent);
    ASSERT_EQ(tree.State.Depth, 2u);
    ASSERT_EQ(tree.State.Path[1].TaskCursor, 1u);
    const std::filesystem::path path = Save(unsaved.GetWorld());

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    ASSERT_TRUE(loadedAgent.IsValid());
    unsaved.GetWorld().AddComponentImmediate(agent, Components::AiPathTrace{});
    loaded.GetWorld().AddComponentImmediate(loadedAgent, Components::AiPathTrace{});

    const uint32 entersBefore = g_Enters.load();
    unsaved.Step();
    ASSERT_EQ(g_Enters.load(), entersBefore) << "the fixture needs a step that enters no task";
    loaded.Step();
    EXPECT_EQ(g_Enters.load(), entersBefore) << "the load entered a task again";

    unsaved.Step(kComparedTicks);
    loaded.Step(kComparedTicks);
    const Components::AiPathTrace& unsavedTrace = *unsaved.GetWorld().GetComponent<Components::AiPathTrace>(agent);
    const Components::AiPathTrace& loadedTrace = *loaded.GetWorld().GetComponent<Components::AiPathTrace>(loadedAgent);
    EXPECT_EQ(unsavedTrace.Count, kComparedTicks + 1);
    EXPECT_TRUE(SamePathTrace(unsavedTrace, loadedTrace));
    EXPECT_EQ(CellsOf(loaded.GetWorld(), loadedAgent)[kEnterCell], CellsOf(unsaved.GetWorld(), agent)[kEnterCell]);
}

// A game can save again before the first AI tick after a load, for example while it is paused. The agent then holds
// the loaded path only, and the second save has the run state of the first one.
TEST_F(AiStateTreeSaveTests, ASaveBeforeTheFirstStepAfterALoadKeepsTheRunState)
{
    const uint16 program = CompileTree(kCampTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    const std::filesystem::path path = Save(unsaved.GetWorld());
    const std::vector<std::string> saved = StateTreeLines(path);
    ASSERT_EQ(saved.size(), 4u) << "the path, the result, the last step and the cooldowns";

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    ASSERT_TRUE(Load(loaded, path).IsValid());
    EXPECT_EQ(StateTreeLines(Save(loaded.GetWorld())), saved);
}

// The agent of a program that does not load holds the loaded path for the whole session, so each save has it.
TEST_F(AiStateTreeSaveTests, ASaveKeepsTheRunStateOfAnAgentWhoseProgramDoesNotLoad)
{
    const GUID savedId = GUID::Generate();
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    CreateAgent(unsaved.GetWorld(), CompileTree(kPatrolTree, savedId));
    unsaved.Step(4);
    const std::filesystem::path path = Save(unsaved.GetWorld());
    const std::vector<std::string> saved = StateTreeLines(path);
    ASSERT_FALSE(saved.empty());
    const GUID missing = GUID::Generate();
    NameAnotherProgram(path, savedId, missing);

    StateTreeAsset resolver(missing);
    Scene::SceneReadOptions options;
    options.AssetResolver = &resolver;
    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = Load(loaded, path, options);
    EXPECT_EQ(StateTreeLines(Save(loaded.GetWorld())), saved) << "before the first step";
    loaded.Step(3);
    ASSERT_TRUE(AIECS::AiRegistry::Get().IsProgramPending(
        loaded.GetWorld().GetComponent<Components::AiAgent>(agent)->Program));
    EXPECT_EQ(StateTreeLines(Save(loaded.GetWorld())), saved) << "after three steps";
}

// A save in the middle of a task keeps the task's memory in the agent's cells: after the load the task continues its
// count, with no Enter, as the run that was never saved does.
TEST_F(AiStateTreeSaveTests, ATaskContinuesFromItsSavedMemoryAfterTheLoad)
{
    const uint16 program = CompileTree(kTallyTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(3);
    ASSERT_EQ(CellsOf(unsaved.GetWorld(), agent).back(), 3u);
    const std::filesystem::path path = Save(unsaved.GetWorld());

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    ASSERT_TRUE(loadedAgent.IsValid());
    unsaved.Step();
    loaded.Step();

    EXPECT_EQ(CellsOf(loaded.GetWorld(), loadedAgent).back(), 4u);
    EXPECT_EQ(CellsOf(loaded.GetWorld(), loadedAgent).back(), CellsOf(unsaved.GetWorld(), agent).back());
}

// A state that cools down at the save stays on its cooldown after the load: the program does not enter it before
// its ready tick.
TEST_F(AiStateTreeSaveTests, ACooldownAtTheSaveHoldsAfterTheLoad)
{
    const uint16 program = CompileTree(kCampTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    const uint32 readyTick = CellsOf(unsaved.GetWorld(), agent).back();
    ASSERT_GT(readyTick, unsaved.GetWorld().GetSingleton<Components::AiClock>()->Tick) << "Strike is not cooling down";
    const std::filesystem::path path = Save(unsaved.GetWorld());

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    unsaved.GetWorld().AddComponentImmediate(agent, Components::AiPathTrace{});
    loaded.GetWorld().AddComponentImmediate(loadedAgent, Components::AiPathTrace{});
    unsaved.Step(kComparedTicks);
    loaded.Step(kComparedTicks);
    EXPECT_TRUE(SamePathTrace(*unsaved.GetWorld().GetComponent<Components::AiPathTrace>(agent),
                              *loaded.GetWorld().GetComponent<Components::AiPathTrace>(loadedAgent)));
    EXPECT_EQ(CellsOf(loaded.GetWorld(), loadedAgent).back(), CellsOf(unsaved.GetWorld(), agent).back());
}

// The program saved and the program loaded: the cooldown states between them differ while the saved path (the root and
// Wait) still matches.
struct CooldownChange
{
    const char* Saved = nullptr;
    const char* Loaded = nullptr;
    /// The cooldown cells of the larger layout: the last cells that the load clears.
    size_t ClearedCells = 0;
};

class AiStateTreeSaveCooldownChangeTests : public AiStateTreeSaveTests, public testing::WithParamInterface<CooldownChange>
{
};

// A cooldown state added, removed or put in the place of another moves the cooldown cells. The cooldowns end as at a
// reload: the last cells of both layouts are cleared, so no state reads a task cell or another state's ready tick.
// One warning names the agent.
TEST_P(AiStateTreeSaveCooldownChangeTests, ACooldownStateChangedAfterTheSaveEndsTheCooldowns)
{
    constexpr uint32 kTaskValue = 1000000;
    const GUID stableId = GUID::Generate();
    const uint16 program = CompileTree(GetParam().Saved, stableId);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    // The last two cells: Strike's cooldown cell and the cell in front of it, which is a task cell when the saved
    // program has one cooldown state.
    std::span<uint32> cells = unsaved.GetWorld().GetComponentForWrite<Components::AiCellsSmall>(agent)->Values;
    if (cells[cells.size() - 2] == 0)
        cells[cells.size() - 2] = kTaskValue;
    const std::array<uint32, 2> savedCells{cells[cells.size() - 2], cells.back()};
    const std::filesystem::path path = Save(unsaved.GetWorld());
    const uint16 changed = CompileTree(GetParam().Loaded, stableId);
    ASSERT_NE(changed, Components::AiAgent::kNoProgram);

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        loaded.Step();
        Logger::Log::Flush();
    }
    // A cleared cell may get a new ready tick in the step, never its saved value. A task cell in front of them stays.
    const std::span<const uint32> loadedCells = CellsOf(loaded.GetWorld(), loadedAgent).last(2);
    for (size_t cell = savedCells.size() - GetParam().ClearedCells; cell < savedCells.size(); ++cell)
    {
        if (savedCells[cell] != 0)
            EXPECT_NE(loadedCells[cell], savedCells[cell]) << "cell " << cell << " of the last two";
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "cooldown states changed"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, loadedAgent.ToString()), 1u);
}

// Added: one slot to two. Removed: two slots to one. Replaced: one slot each, held by another state.
INSTANTIATE_TEST_SUITE_P(Layout, AiStateTreeSaveCooldownChangeTests,
                         testing::Values(CooldownChange{kCampTree, kCampWithGuard, 2},
                                         CooldownChange{kCampWithGuard, kCampTree, 2},
                                         CooldownChange{kCampTree, kCampWithOtherStrike, 1}));

// A state with the `all` join whose first task stopped before the save keeps it stopped: the task does not tick again,
// and the trace after the load equals the trace of the run that was never saved.
TEST_F(AiStateTreeSaveTests, AStoppedTaskOfAnAllJoinStaysStoppedAfterTheLoad)
{
    const uint16 program = CompileTree(kScoutTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(2);
    const Components::AiStateTree& tree = *unsaved.GetWorld().GetComponent<Components::AiStateTree>(agent);
    ASSERT_EQ(tree.State.Depth, 2u);
    ASSERT_EQ(tree.State.Path[1].DoneTasks, 1u) << "Once has not stopped alone";
    const std::filesystem::path path = Save(unsaved.GetWorld());

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    unsaved.GetWorld().AddComponentImmediate(agent, Components::AiPathTrace{});
    loaded.GetWorld().AddComponentImmediate(loadedAgent, Components::AiPathTrace{});
    unsaved.Step(kComparedTicks);
    loaded.Step(kComparedTicks);
    EXPECT_TRUE(SamePathTrace(*unsaved.GetWorld().GetComponent<Components::AiPathTrace>(agent),
                              *loaded.GetWorld().GetComponent<Components::AiPathTrace>(loadedAgent)));
}

// The program file changed between the save and the load: the agent keeps the root, whose id and tasks remain,
// with its entered tick, and enters a child again. One warning names the agent, the program and the state.
class AiStateTreeSaveChangeTests : public AiStateTreeSaveTests, public testing::WithParamInterface<const char*>
{
};

TEST_P(AiStateTreeSaveChangeTests, AChangedStateIsEnteredAgainUnderTheKeptRoot)
{
    const GUID stableId = GUID::Generate();
    const uint16 program = CompileTree(kPatrolTree, stableId);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    const uint32 rootEntered = unsaved.GetWorld().GetComponent<Components::AiStateTree>(agent)->State.Path[0].EnteredTick;
    const std::filesystem::path path = Save(unsaved.GetWorld());
    const uint16 changed = CompileTree(GetParam(), stableId);
    ASSERT_NE(changed, Components::AiAgent::kNoProgram);

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        loaded.Step();
        Logger::Log::Flush();
    }
    const Components::AiStateTree& tree = *loaded.GetWorld().GetComponent<Components::AiStateTree>(loadedAgent);
    ASSERT_EQ(tree.State.Depth, 2u);
    EXPECT_EQ(tree.State.Path[0].EnteredTick, rootEntered);
    EXPECT_EQ(tree.State.Path[1].EnteredTick, loaded.GetWorld().GetSingleton<Components::AiClock>()->Tick);
    EXPECT_EQ(loaded.GetWorld().GetComponent<Components::AiAgent>(loadedAgent)->PathProgram, changed);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "state 2 of the saved path"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, loadedAgent.ToString()), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "keep a state's id when you rename it"), 1u);
}

INSTANTIATE_TEST_SUITE_P(Change, AiStateTreeSaveChangeTests,
                         testing::Values(kPatrolWithoutWalk, kPatrolWithOtherWalkTasks,
                                         kPatrolWithOtherWalkTasksOfTheSameCount));

// A saved frame whose stopped tasks or runs left do not fit the state does not match: the agent keeps the root and
// enters Walk again, with one warning. Walk has two tasks and repeats once.
class AiStateTreeSaveFrameBoundsTests : public AiStateTreeSaveTests,
                                        public testing::WithParamInterface<std::pair<size_t, const char*>>
{
};

TEST_P(AiStateTreeSaveFrameBoundsTests, AFrameOutsideTheStateIsEnteredAgain)
{
    const uint16 program = CompileTree(kPatrolTree, GUID::Generate());
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    const uint32 rootEntered = unsaved.GetWorld().GetComponent<Components::AiStateTree>(agent)->State.Path[0].EnteredTick;
    const std::filesystem::path path = Save(unsaved.GetWorld());
    SetSavedFrameField(path, 2, GetParam().first, GetParam().second);

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        loaded.Step();
        Logger::Log::Flush();
    }
    const Components::AiStateTree& tree = *loaded.GetWorld().GetComponent<Components::AiStateTree>(loadedAgent);
    ASSERT_EQ(tree.State.Depth, 2u);
    EXPECT_EQ(tree.State.Path[0].EnteredTick, rootEntered);
    EXPECT_EQ(tree.State.Path[1].EnteredTick, loaded.GetWorld().GetSingleton<Components::AiClock>()->Tick);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "state 2 of the saved path"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "its saved progress does not fit the state"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "a lower repeat count or fewer tasks than the save holds"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "keep a state's id"), 0u);
}

// Field 4 is the stopped tasks (bit 2 is a third task), field 5 the runs left (Walk repeats once).
INSTANTIATE_TEST_SUITE_P(Bounds, AiStateTreeSaveFrameBoundsTests,
                         testing::Values(std::pair<size_t, const char*>{4, "4"},
                                         std::pair<size_t, const char*>{5, "2"}));

// Only a game save keeps the run state of a state tree. A save with the default options, as the editor writes an
// authored scene, holds no AiStateTree line also after the movers stepped; a game save of the same world holds the
// lines, and a load continues the saved path.
TEST_F(AiStateTreeSaveTests, OnlyAGameSaveHoldsTheAiStateTreeLines)
{
    const uint16 program = CompileTree(kPatrolTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld stepped(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(stepped.GetWorld(), program);
    stepped.Step(4);
    const Components::AiStateTree savedTree = *stepped.GetWorld().GetComponent<Components::AiStateTree>(agent);
    ASSERT_EQ(savedTree.State.Depth, 2u);

    const std::filesystem::path authored = m_Directory.Path() / "authored.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(stepped.GetWorld(), authored, Scene::SceneWriteOptions{}));
    const std::string authoredText = ReadText(authored);
    EXPECT_NE(authoredText.find("AiAgent.program"), std::string::npos);
    EXPECT_EQ(authoredText.find("AiStateTree"), std::string::npos) << authoredText;

    const std::filesystem::path gameSave = Save(stepped.GetWorld());
    EXPECT_NE(ReadText(gameSave).find("AiStateTree.path = [(1, "), std::string::npos);
    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, gameSave);
    loaded.Step();
    const Components::AiStateTree& tree = *loaded.GetWorld().GetComponent<Components::AiStateTree>(loadedAgent);
    ASSERT_EQ(tree.State.Depth, 2u);
    EXPECT_EQ(tree.State.Path[0].EnteredTick, savedTree.State.Path[0].EnteredTick);
    EXPECT_EQ(tree.State.Path[1].EnteredTick, savedTree.State.Path[1].EnteredTick);
}

// A state with two repeat modifiers runs by the first. The load reads the same one: the saved runs left of the first
// modifier fit, the path continues with no warning, and the trace equals the run that was never saved.
TEST_F(AiStateTreeSaveTests, TheLoadAndTheInterpreterReadTheSameRepeatModifier)
{
    const uint16 program = CompileTree(kPatrolWithTwoRepeats, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    ASSERT_EQ(unsaved.GetWorld().GetComponent<Components::AiStateTree>(agent)->State.Path[1].RepeatsLeft, 3u);
    const std::filesystem::path path = Save(unsaved.GetWorld());

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    unsaved.GetWorld().AddComponentImmediate(agent, Components::AiPathTrace{});
    loaded.GetWorld().AddComponentImmediate(loadedAgent, Components::AiPathTrace{});
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        loaded.Step(kComparedTicks);
        Logger::Log::Flush();
    }
    unsaved.Step(kComparedTicks);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, loadedAgent.ToString()), 0u);
    EXPECT_TRUE(SamePathTrace(*unsaved.GetWorld().GetComponent<Components::AiPathTrace>(agent),
                              *loaded.GetWorld().GetComponent<Components::AiPathTrace>(loadedAgent)));
}

// A saved path with no cooldowns line ends the cooldowns, and the warning gives that reason, not a change of the
// program.
TEST_F(AiStateTreeSaveTests, ASaveWithNoCooldownLineEndsTheCooldownsWithThatReason)
{
    const uint16 program = CompileTree(kCampTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    const uint32 strikeReady = CellsOf(unsaved.GetWorld(), agent).back();
    ASSERT_NE(strikeReady, 0u);
    const std::filesystem::path path = Save(unsaved.GetWorld());
    std::string text = ReadText(path);
    const size_t line = text.find("AiStateTree.cooldowns = ");
    ASSERT_NE(line, std::string::npos);
    text.erase(line, text.find('\n', line) + 1 - line);
    WriteText(path, text);

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        loaded.Step();
        Logger::Log::Flush();
    }
    EXPECT_NE(CellsOf(loaded.GetWorld(), loadedAgent).back(), strikeReady);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "holds no cooldown layout"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "cooldown states changed"), 0u);
}

// A program with no cooldown states has no cooldowns to end: a save with no cooldowns line loads with no warning.
TEST_F(AiStateTreeSaveTests, AProgramWithNoCooldownStatesLoadsASaveWithNoCooldownLineWithNoWarning)
{
    const uint16 program = CompileTree(kPatrolTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    const std::filesystem::path path = Save(unsaved.GetWorld());
    std::string text = ReadText(path);
    const size_t line = text.find("AiStateTree.cooldowns = ");
    ASSERT_NE(line, std::string::npos);
    text.erase(line, text.find('\n', line) + 1 - line);
    WriteText(path, text);

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        loaded.Step();
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, loadedAgent.ToString()), 0u);
    EXPECT_EQ(loaded.GetWorld().GetComponent<Components::AiStateTree>(loadedAgent)->State.Depth, 2u);
}

// A root that does not match the program starts the program again, with one warning.
TEST_F(AiStateTreeSaveTests, ARootThatDoesNotMatchStartsTheProgramAgain)
{
    const GUID stableId = GUID::Generate();
    const uint16 program = CompileTree(kPatrolTree, stableId);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    const std::filesystem::path path = Save(unsaved.GetWorld());
    ASSERT_NE(CompileTree(kPatrolWithOtherRoot, stableId), Components::AiAgent::kNoProgram);

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    loaded.GetWorld().AddComponentImmediate(loadedAgent, Components::AiPathTrace{});
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        loaded.Step();
        Logger::Log::Flush();
    }
    const Components::AiPathTrace& trace = *loaded.GetWorld().GetComponent<Components::AiPathTrace>(loadedAgent);
    ASSERT_EQ(trace.Count, 1u);
    EXPECT_EQ(trace.Records[0].Move.Cause, AI::StateTreeMoveCause::Start);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "state 1 of the saved path"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "starts the program at its root"), 1u);
}

// A save that loads before its program asset keeps the path until the engine's loader binds the program; then the
// agent continues the path with no enter function.
TEST_F(AiStateTreeSaveTests, APendingProgramContinuesTheSavedPathWhenItBinds)
{
    const GUID savedId = GUID::Generate();
    const uint16 program = CompileTree(kPatrolTree, savedId);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(4);
    const Components::AiStateTree savedTree = *unsaved.GetWorld().GetComponent<Components::AiStateTree>(agent);
    // The scene names an asset that no registered program has: the load reserves a pending program.
    const std::filesystem::path path = Save(unsaved.GetWorld());
    const GUID assetId = GUID::Generate();
    NameAnotherProgram(path, savedId, assetId);
    const std::filesystem::path file = m_Directory.Path() / "patrol.scribe";
    WriteText(file, kPatrolTree);
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(assetId, file);
    ASSERT_TRUE(asset->Load());
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    assets.RegisterLoadedAsset(assetId, asset);

    StateTreeAsset resolver(assetId);
    Scene::SceneReadOptions options;
    options.AssetResolver = &resolver;
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    AIECS::AiTestWorld loaded(registry, kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path, options);
    const uint16 pending = loaded.GetWorld().GetComponent<Components::AiAgent>(loadedAgent)->Program;
    ASSERT_TRUE(registry.IsProgramPending(pending));
    loaded.Step();

    AIECS::AiProgramLoader loader(registry, assets);
    loader.Update();
    ASSERT_FALSE(registry.IsProgramPending(pending));
    loaded.GetWorld().AddComponentImmediate(loadedAgent, Components::AiPathTrace{});
    loaded.Step();
    const Components::AiPathTrace& trace = *loaded.GetWorld().GetComponent<Components::AiPathTrace>(loadedAgent);
    ASSERT_EQ(trace.Count, 1u);
    EXPECT_NE(trace.Records[0].Move.Cause, AI::StateTreeMoveCause::Start);
    const Components::AiStateTree& tree = *loaded.GetWorld().GetComponent<Components::AiStateTree>(loadedAgent);
    ASSERT_EQ(tree.State.Depth, savedTree.State.Depth);
    EXPECT_EQ(tree.State.Path[0].EnteredTick, savedTree.State.Path[0].EnteredTick);
    EXPECT_EQ(tree.State.Path[1].EnteredTick, savedTree.State.Path[1].EnteredTick);
    assets.Shutdown();
}

// An entity that a task keeps in the program's entity cells saves as a reference: after a load into a new world,
// whose entities have other ids, the cells name the same entity.
TEST_F(AiStateTreeSaveTests, AnEntityInAnEntityCellNamesTheSameEntityAfterTheLoad)
{
    const uint16 program = CompileTree(kHuntTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    ECS::World& world = unsaved.GetWorld();
    const ECS::EntityHandle filler = world.CreateEntity();
    const ECS::EntityHandle prey = CreateNamed(world, "Prey");
    CreateNamed(world, "Other");
    const ECS::EntityHandle agent = CreateAgent(world, program);
    world.DestroyEntityImmediate(filler);
    AIECS::WriteEntityCells(world.GetComponentForWrite<Components::AiCellsSmall>(agent)->Values, kPreyCell, prey);
    unsaved.Step(2);
    const std::filesystem::path path = Save(world);

    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    const ECS::EntityHandle loadedPrey = FindNamed(loaded.GetWorld(), "Prey");
    ASSERT_NE(loadedPrey, prey) << "the fixture needs ids that change in the load";
    EXPECT_EQ(AIECS::ReadEntityCells(CellsOf(loaded.GetWorld(), loadedAgent), kPreyCell), loadedPrey);
}

// An agent whose entity cells reach into the cells that the program's cooldowns take does not decide, and the log
// names the cells and the fix once.
TEST_F(AiStateTreeSaveTests, EntityCellsThatReachTheCooldownCellsAreRefused)
{
    constexpr const char* kTree = R"({ "entityCells": [6], "root": { "id": 1, "name": "Hunt", "children": [
        { "id": 2, "name": "Strike", "tasks": ["StateTreeSave.Quick"],
          "modifiers": [ { "kind": "cooldown", "ticks": 10 } ] } ] } })";
    const uint16 program = CompileTree(kTree, GUID::Generate());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(test.GetWorld(), program);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step(2);
        Logger::Log::Flush();
    }
    EXPECT_EQ(test.GetWorld().GetComponent<Components::AiAgent>(agent)->PathProgram, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "entity cells up to cell 7"), 1u);
}
