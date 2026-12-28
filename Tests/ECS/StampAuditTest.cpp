// The stamp audit (ECS/StampAudit.h): with the wave trace on, each system's sample counts the
// chunk columns the system marked changed and those of them whose bytes it left equal, and
// the log names a system that marks one component falsely in 60 updates in a row.
// Debug instrumentation only: a Release build has no audit and this file has no test.

#include "Types/Types.h"

#if GE_DEBUG_INSTRUMENTATION

#include <gtest/gtest.h>

#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/StampAudit.h"
#include "ECS/SystemWaveTrace.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "LogCapture.h"
#include "TestComponents.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;
using namespace GameEngine::ECS::test;

namespace GameEngine::ECS
{
struct StampAuditLogTestAccess
{
    // Grants that the log recorded, and hashed, in the update in flight.
    static uint32 RecordedGrants(const StampAuditLog& log) { return log.m_GrantCount.load(std::memory_order_relaxed); }
};
} // namespace GameEngine::ECS

namespace
{
class CallbackSystem : public ISystem
{
  public:
    CallbackSystem(const char* name, std::function<void(World&)> update) : m_Name(name), m_Update(std::move(update)) {}
    void Update(World& world, float32) override { m_Update(world); }
    const char* GetName() const override { return m_Name; }

  private:
    const char* m_Name;
    std::function<void(World&)> m_Update;
};

class StampAuditTest : public ::testing::Test
{
  protected:
    // Spawns `count` entities with Position at x = 1, 2, 3, ... and returns them.
    std::vector<EntityHandle> SpawnPositions(std::size_t count)
    {
        std::vector<EntityHandle> handles;
        for (std::size_t i = 0; i < count; ++i)
            handles.push_back(TheWorld.CreateHandle(Position{static_cast<float32>(i + 1), 0, 0}));
        return handles;
    }

    std::size_t ChunksOf(EntityHandle entity) const
    {
        const Archetype* archetype = TheWorld.GetEntityArchetype(entity);
        return archetype->GetTable().GetChunkCount();
    }

    // The test's one system, alone in its wave.
    void SetSystem(const char* name, std::function<void(World&)> update)
    {
        Manager.AddSystem<CallbackSystem>(name, std::move(update));
        SystemExecutionPlan plan;
        plan.Waves.push_back({{0}});
        Manager.SetExecutionPlan(std::move(plan));
        Manager.GetWaveTrace().SetEnabled(true);
    }

    // Runs `frames` traced frames and returns the system's sample of the newest one.
    SystemWaveTrace::SystemSample RunTraced(int frames = 1)
    {
        for (int i = 0; i < frames; ++i)
            Manager.Update(TheWorld, 0.016f);
        SystemWaveTrace::FrameSet recorded;
        Manager.GetWaveTrace().CopyFrames(recorded, 1);
        EXPECT_EQ(recorded.Frames.size(), 1u);
        EXPECT_EQ(recorded.Systems.size(), 1u);
        return recorded.Systems.empty() ? SystemWaveTrace::SystemSample{} : recorded.Systems[0];
    }

    JobSystem::WorkStealingThreadPool Pool{2};
    World TheWorld{&Pool};
    SystemManager Manager{&Pool};
};
} // namespace

TEST_F(StampAuditTest, AWriteQueryThatChangesNothingMarksEveryVisitedChunkFalse)
{
    const std::vector<EntityHandle> handles = SpawnPositions(2000);
    const std::size_t chunks = ChunksOf(handles.front());
    ASSERT_GE(chunks, 2u);
    SetSystem("ClampsAtZero", [](World& world)
              {
                  world.Query<Write<Position>>().Each([](Position& position)
                                                      { position.x = std::max(position.x, 0.0f); });
              });

    const SystemWaveTrace::SystemSample sample = RunTraced();
    EXPECT_EQ(sample.StampedChunks, chunks);
    EXPECT_EQ(sample.FalseStamps, chunks);
}

TEST_F(StampAuditTest, AWriteQueryThatChangesOneEntityLeavesItsChunkTrue)
{
    const std::vector<EntityHandle> handles = SpawnPositions(10);
    ASSERT_EQ(ChunksOf(handles.front()), 1u);
    const EntityHandle moved = handles[3];
    SetSystem("MovesOne", [moved](World& world)
              {
                  world.Query<Write<Position>>().Each([moved](EntityHandle entity, Position& position)
                                                      {
                                                          if (entity == moved)
                                                              position.y += 1.0f;
                                                      });
              });

    const SystemWaveTrace::SystemSample sample = RunTraced();
    EXPECT_EQ(sample.StampedChunks, 1u);
    EXPECT_EQ(sample.FalseStamps, 0u);
}

// A parallel query's units run on the workers. A grant inside a unit counts for the system
// that forked it. The caller runs no unit until a worker has run one.
TEST_F(StampAuditTest, AGrantInAParallelUnitCountsForTheForkingSystem)
{
    const std::vector<EntityHandle> handles = SpawnPositions(2000);
    const std::size_t chunks = ChunksOf(handles.front());
    std::atomic<uint32> workerUnits{0};
    SetSystem("GrantsInUnits", [&workerUnits, this](World& world)
              {
                  world.Query<Read<Position>>().Parallel(
                      [&workerUnits, &world, this](EntityHandle entity, const Position&)
                      {
                          if (Pool.GetCurrentWorkerId() != SIZE_MAX)
                              workerUnits.fetch_add(1, std::memory_order_relaxed);
                          else
                              while (workerUnits.load(std::memory_order_relaxed) == 0)
                                  std::this_thread::yield();
                          // A write grant that writes nothing.
                          world.GetComponentForWrite<Position>(entity);
                      },
                      1);
              });

    const SystemWaveTrace::SystemSample sample = RunTraced();
    ASSERT_GT(workerUnits.load(), 0u);
    EXPECT_EQ(sample.StampedChunks, chunks);
    EXPECT_EQ(sample.FalseStamps, chunks);
}

// GetComponentForWrite and a set of a component the entity has record the bytes before the
// first grant of the chunk column: a later grant into the same column hides no earlier write.
TEST_F(StampAuditTest, AGrantOutsideAQueryComparesTheBytesBeforeTheFirstGrant)
{
    const std::vector<EntityHandle> positions = SpawnPositions(2);
    const EntityHandle healthy = TheWorld.CreateHandle(Health{80, 100});
    SetSystem("GrantsByEntity", [&positions, healthy](World& world)
              {
                  world.GetComponentForWrite<Position>(positions[1])->z = 5.0f;
                  world.GetComponentForWrite<Position>(positions[0]);
                  world.AddComponentImmediate(healthy, Health{80, 100});
              });

    const SystemWaveTrace::SystemSample sample = RunTraced();
    EXPECT_EQ(sample.StampedChunks, 2u);
    EXPECT_EQ(sample.FalseStamps, 1u);
}

// Grants by entity in shuffled order go from chunk to chunk. The log records and hashes each
// chunk column once in an update, not once for each grant.
TEST_F(StampAuditTest, GrantsByEntityInShuffledOrderRecordEachChunkColumnOnce)
{
    std::vector<EntityHandle> handles = SpawnPositions(2000);
    const std::size_t chunks = ChunksOf(handles.front());
    ASSERT_GE(chunks, 2u);
    // A fixed linear congruential shuffle: consecutive grants seldom share a chunk.
    uint64 state = 12345;
    for (std::size_t i = handles.size() - 1; i > 0; --i)
    {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        std::swap(handles[i], handles[static_cast<std::size_t>(state >> 33) % (i + 1)]);
    }
    uint32 recorded = 0;
    SetSystem("GrantsInShuffledOrder", [&handles, &recorded](World& world)
              {
                  for (const EntityHandle entity : handles)
                      world.GetComponentForWrite<Position>(entity);
                  recorded = StampAuditLogTestAccess::RecordedGrants(*StampAuditLog::Current());
              });

    const SystemWaveTrace::SystemSample sample = RunTraced(2);
    EXPECT_LE(recorded, chunks);
    EXPECT_EQ(sample.StampedChunks, chunks);
    EXPECT_EQ(sample.FalseStamps, chunks);
}

// A managed write span (Archetype::GetChunkDataRaw, the path of a C# ref parameter) is a grant.
TEST_F(StampAuditTest, AManagedWriteSpanThatChangesNothingIsFalse)
{
    const std::vector<EntityHandle> handles = SpawnPositions(10);
    Archetype* archetype = TheWorld.GetEntityArchetype(handles.front());
    SetSystem("SpanWriter", [archetype](World&)
              { archetype->GetChunkDataRaw(GetComponentTypeId<Position>(), 0); });

    const SystemWaveTrace::SystemSample sample = RunTraced();
    EXPECT_EQ(sample.StampedChunks, 1u);
    EXPECT_EQ(sample.FalseStamps, 1u);
}

TEST_F(StampAuditTest, AWriteBatchCountsDistinctColumnsAcrossInterleavedChildren)
{
    const auto parts = SpawnPositions(196);
    std::vector<EntityHandle> lights;
    for (int i = 0; i < 45; ++i)
        lights.push_back(TheWorld.CreateHandle(Position{}, Health{80, 100}));
    TheWorld.ProcessCommands();
    std::vector<EntityHandle> children;
    for (std::size_t i = 0; i < parts.size(); ++i)
    {
        children.push_back(parts[i]);
        if (i < lights.size())
            children.push_back(lights[i]);
    }
    SetSystem("WritesChildren", [&children](World& world)
              { world.StampComponentWriteBatch(children.data(), children.size(), GetComponentTypeId<Position>()); });

    const SystemWaveTrace::SystemSample sample = RunTraced();
    EXPECT_EQ(sample.StampedChunks, ChunksOf(parts.front()) + ChunksOf(lights.front()));
    EXPECT_EQ(sample.FalseStamps, 0u);
}

// World::StampComponentWriteBatch comes after the write: it counts as a mark and is never false.
TEST_F(StampAuditTest, AStampAfterTheWriteCountsAndIsNeverFalse)
{
    const std::vector<EntityHandle> handles = SpawnPositions(3);
    SetSystem("StampsAfterWrite", [&handles](World& world)
              { world.StampComponentWriteBatch(handles.data(), handles.size(), GetComponentTypeId<Position>()); });

    const SystemWaveTrace::SystemSample sample = RunTraced();
    EXPECT_EQ(sample.StampedChunks, 1u);
    EXPECT_EQ(sample.FalseStamps, 0u);
}

TEST_F(StampAuditTest, TheLogNamesASystemThatMarksAComponentFalselyInSixtyUpdatesInARow)
{
    SpawnPositions(10);
    SetSystem("ClampsAtZero", [](World& world)
              {
                  world.Query<Write<Position>>().Each([](Position& position)
                                                      { position.x = std::max(position.x, 0.0f); });
              });
    const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(GetComponentTypeId<Position>());
    ASSERT_NE(info, nullptr);

    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    Logger::Log::Warning("capture is live");
    const auto reports = [&lines]
    {
        Logger::Log::Flush();
        return std::count_if(lines.begin(), lines.end(), [](const std::string& line)
                             { return line.find("System 'ClampsAtZero'") != std::string::npos; });
    };

    RunTraced(static_cast<int>(StampAuditLog::kReportAfterUpdates) - 1);
    EXPECT_EQ(reports(), 0);
    RunTraced(static_cast<int>(StampAuditLog::kReportAfterUpdates) + 5);
    ASSERT_EQ(reports(), 1);
    ASSERT_NE(std::find(lines.begin(), lines.end(), "capture is live"), lines.end());
    const std::string& report = *std::find_if(lines.begin(), lines.end(), [](const std::string& line)
                                              { return line.find("System 'ClampsAtZero'") != std::string::npos; });
    EXPECT_NE(report.find("marks " + info->Name + " changed"), std::string::npos) << report;
    EXPECT_NE(report.find("World::GetComponentForWrite"), std::string::npos) << report;
    // The C# fix too: all C# systems report under the one native system that runs them.
    EXPECT_NE(report.find("ComponentType<" + info->Name + ">.Set"), std::string::npos) << report;
}

#endif // GE_DEBUG_INSTRUMENTATION
