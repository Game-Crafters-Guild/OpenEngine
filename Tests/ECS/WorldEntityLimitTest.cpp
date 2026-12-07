// A world holds at most its entity limit, kMaxEntities. A create past the limit returns an invalid handle (or an
// empty batch) and logs one error. It never hands out a handle that aliases a live entity, and it never writes
// another entity's metadata. GetEntityRoom is the one room rule that every create path and the scene
// loaders read. The tests lower the limit to kTestLimit through WorldTestAccess.

#include "ECS/ClonePlan.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/EntityRemap.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "LogCapture.h"
#include "Types/StringUtils.h"
#include "WorldTestAccess.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace WorldEntityLimitTestTypes
{
struct LimitProbeValue
{
    int32_t Value = 0;
};
} // namespace WorldEntityLimitTestTypes

namespace
{
using WorldEntityLimitTestTypes::LimitProbeValue;

constexpr int32_t kFirstValue = 7;
constexpr std::size_t kTestLimit = 1'000;

// Fills the world to one entity under kTestLimit. The first entity carries kFirstValue.
EntityHandle FillToOneUnderTheLimit(World& world)
{
    const EntityHandle first = world.CreateEntity();
    world.AddComponentImmediate(first, LimitProbeValue{kFirstValue});
    const std::vector<EntityHandle> rest = world.CreateBatchHandle(kTestLimit - 2u);
    EXPECT_EQ(rest.size(), kTestLimit - 2u);
    EXPECT_EQ(world.GetEntityCount(), kTestLimit - 1u);
    return first;
}

// Fills the world to kTestLimit.
EntityHandle FillToTheLimit(World& world)
{
    const EntityHandle first = FillToOneUnderTheLimit(world);
    EXPECT_TRUE(world.CreateEntity().IsValid());
    EXPECT_EQ(world.GetEntityRoom(), 0u);
    return first;
}

bool IsRefusalLine(const std::string& line)
{
    return line.find("refused an entity") != std::string::npos;
}

std::size_t CountLinesNamingTheLimit(const std::vector<std::string>& lines)
{
    const std::string limit = FormatGroupedInteger(kTestLimit);
    return static_cast<std::size_t>(std::count_if(lines.begin(), lines.end(), [&limit](const std::string& line)
                                                  { return line.find(limit) != std::string::npos; }));
}
} // namespace

TEST(WorldEntityLimitTest, CreatePastTheLimitIsRefusedAndLogsOnce)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world;
    WorldTestAccess::SetEntityLimit(world, kTestLimit);
    const EntityHandle first = FillToOneUnderTheLimit(world);

    const EntityHandle last = world.CreateEntity();
    ASSERT_TRUE(last.IsValid()) << "the world refused an entity under kTestLimit";
    EXPECT_EQ(world.GetEntityCount(), kTestLimit);

    const EntityHandle refused = world.CreateEntity();
    const EntityHandle refusedAgain = world.CreateEntity();
    EXPECT_FALSE(refused.IsValid()) << "entity " << kTestLimit << " was created past kTestLimit";
    EXPECT_FALSE(refusedAgain.IsValid()) << "a create past kTestLimit returned handle " << refusedAgain.ToString();
    EXPECT_NE(refusedAgain, first) << "a create past kTestLimit aliased the first entity";
    EXPECT_EQ(world.GetEntityCount(), kTestLimit);
    ASSERT_NE(world.GetComponent<LimitProbeValue>(first), nullptr);
    EXPECT_EQ(world.GetComponent<LimitProbeValue>(first)->Value, kFirstValue);
    Logger::Log::Flush();
    EXPECT_EQ(CountLinesNamingTheLimit(lines), 1u) << "the refusal must log one error that names kTestLimit";
}

// The room counts the free indices as well as the indices the world has not issued yet.
TEST(WorldEntityLimitTest, EntitiesDestroyedAtTheLimitMakeRoomForTheirCount)
{
    World world;
    WorldTestAccess::SetEntityLimit(world, kTestLimit);
    const EntityHandle first = FillToOneUnderTheLimit(world);
    const EntityHandle last = world.CreateEntity();
    ASSERT_TRUE(last.IsValid());
    ASSERT_EQ(world.GetEntityRoom(), 0u);

    world.DestroyEntityImmediate(first);
    world.DestroyEntityImmediate(last);

    EXPECT_EQ(world.GetEntityRoom(), 2u);
    EXPECT_TRUE(world.CreateBatchHandle(3u).empty()) << "a batch larger than the freed room was created";
    EXPECT_EQ(world.CreateBatchHandle(2u).size(), 2u) << "the freed indices did not make room";
    EXPECT_EQ(world.GetEntityRoom(), 0u);
}

TEST(WorldEntityLimitTest, BatchThatDoesNotFitUnderTheLimitIsRefusedWhole)
{
    World world;
    WorldTestAccess::SetEntityLimit(world, kTestLimit);
    FillToOneUnderTheLimit(world);

    EXPECT_EQ(world.GetEntityRoom(), 1u);
    EXPECT_TRUE(world.CreateBatchHandle(2u).empty()) << "a batch past kTestLimit was created in part";
    EXPECT_EQ(world.GetEntityCount(), kTestLimit - 1u);
    EXPECT_EQ(world.CreateBatchHandle(1u).size(), 1u) << "a batch that fits was refused";
}

TEST(WorldEntityLimitTest, CheckEntityRoomLogsOnceUntilClearWhenCountExceedsRoom)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world;
    EXPECT_EQ(world.GetEntityLimit(), kMaxEntities);
    WorldTestAccess::SetEntityLimit(world, kTestLimit);
    EXPECT_EQ(world.GetEntityLimit(), kTestLimit);
    FillToOneUnderTheLimit(world);

    const std::string refusalPrefix = "[ECS] World " + std::to_string(world.GetWorldId()) + " refused ";
    EXPECT_TRUE(world.CheckEntityRoom(1u));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, refusalPrefix), 0u);

    EXPECT_FALSE(world.CheckEntityRoom(2u));
    EXPECT_FALSE(world.CheckEntityRoom(std::numeric_limits<std::uint64_t>::max()));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, refusalPrefix), 1u)
        << "CheckEntityRoom must log the refusal once until Clear";
    EXPECT_EQ(std::count_if(lines.begin(), lines.end(), IsRefusalLine), 0)
        << "CheckEntityRoom must not log the single-create refusal text";
    EXPECT_EQ(TestLog::CountLinesContaining(
                  lines, "refused 2 entities before creation (room for 1) at 999 entities: "
                         "the world has room for 1 more. Unload a scene, or remove objects."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, world.DescribeEntityLimit()), 0u);
    EXPECT_EQ(CountLinesNamingTheLimit(lines), 0u);

    world.Clear();
    EXPECT_TRUE(world.CheckEntityRoom(kTestLimit));
    EXPECT_FALSE(world.CheckEntityRoom(kTestLimit + 1u));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, refusalPrefix), 2u);
    EXPECT_EQ(CountLinesNamingTheLimit(lines), 1u);
    EXPECT_EQ(std::count_if(lines.begin(), lines.end(), IsRefusalLine), 0);
    EXPECT_EQ(TestLog::CountLinesContaining(
                  lines, "refused 1,001 entities before creation (room for 1,000) at 0 entities: " +
                             world.DescribeEntityLimit()),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the world has room for"), 1u);

    world.Clear();
    ASSERT_EQ(world.CreateBatchHandle(2u).size(), 2u);
    EXPECT_FALSE(world.CheckEntityRoom(kTestLimit + 1u));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(lines, refusalPrefix), 3u);
    EXPECT_EQ(TestLog::CountLinesContaining(
                  lines, "refused 1,001 entities before creation (room for 998) at 2 entities: " +
                             world.DescribeEntityLimit()),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the world has room for"), 1u);
}

// A slot that issued its last handle version is used for good: the world is full with one entity
// fewer, and the refusal names the spent slots as the cause.
TEST(WorldEntityLimitTest, ARetiredSlotCountsAsUsedAndTheRefusalNamesIt)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world;
    WorldTestAccess::SetEntityLimit(world, kTestLimit);
    const EntityHandle first = world.CreateEntity();
    world.DestroyEntityImmediate(first);
    WorldTestAccess::SetDeadSlotVersion(world, first.Index, kMaxEntityVersion - 1u);
    const EntityHandle churned = world.CreateEntity();
    ASSERT_EQ(churned, EntityHandle(first.Index, kMaxEntityVersion));
    world.DestroyEntityImmediate(churned);
    ASSERT_EQ(world.GetRetiredSlotCount(), 1u);
    EXPECT_EQ(world.GetEntityRoom(), kTestLimit - 1u);

    EXPECT_EQ(world.CreateBatchHandle(kTestLimit - 1u).size(), kTestLimit - 1u);
    EXPECT_FALSE(world.CreateEntity().IsValid()) << "a create took the retired slot";
    EXPECT_EQ(world.GetEntityCount(), kTestLimit - 1u);
    Logger::Log::Flush();
    ASSERT_EQ(std::count_if(lines.begin(), lines.end(), IsRefusalLine), 1);
    const auto refusal = std::find_if(lines.begin(), lines.end(), IsRefusalLine);
    EXPECT_NE(refusal->find("1 of its slots are spent, each by 2,147,483,647 entities"), std::string::npos) << *refusal;
    EXPECT_EQ(refusal->find("the scene needs more"), std::string::npos) << "a world full of spent slots blames the scene";
}

namespace
{
// One create path: true when it created an entity in `world`. `first` is a live entity to clone.
struct CreatePath
{
    const char* Name;
    std::function<bool(World& world, EntityHandle first)> Create;
};

bool CreateEntityPath(World& world, EntityHandle)
{
    return world.CreateEntity().IsValid();
}

bool CreateDirectPath(World& world, EntityHandle)
{
    world.BeginBulkOperations();
    const EntityHandle created = world.CreateDirect();
    world.EndBulkOperations();
    return created.IsValid();
}

bool CreateHandlePath(World& world, EntityHandle)
{
    return world.CreateHandle(LimitProbeValue{9}).IsValid();
}

bool CreateInArchetypeHandlePath(World& world, EntityHandle)
{
    return world.CreateInArchetypeHandle<LimitProbeValue>().IsValid();
}

bool CreateFromBundleHandlePath(World& world, EntityHandle)
{
    ComponentBundle bundle;
    bundle.Add(LimitProbeValue{9});
    return world.CreateFromBundleHandle(bundle).IsValid();
}

bool CreateFromSignatureHandlePath(World& world, EntityHandle)
{
    ComponentSignature signature;
    signature.Add(GetComponentTypeId<LimitProbeValue>());
    return world.CreateFromSignatureHandle(signature).IsValid();
}

bool CloneEntityPath(World& world, EntityHandle first)
{
    return world.CloneEntity(first).IsValid();
}

bool CreateBatchHandlePath(World& world, EntityHandle)
{
    return !world.CreateBatchHandle(1u).empty();
}

bool CreateBatchHandleWithComponentsPath(World& world, EntityHandle)
{
    return !world.CreateBatchHandle(1u, LimitProbeValue{9}).empty();
}

bool CreateBatchWithInitPath(World& world, EntityHandle)
{
    return !world.CreateBatchWithInit<LimitProbeValue>(1u, [](std::size_t, LimitProbeValue&) {}).empty();
}

bool CreateBatchFromBundlePath(World& world, EntityHandle)
{
    ComponentBundle bundle;
    bundle.Add(LimitProbeValue{9});
    return !world.CreateBatchFromBundle(1u, bundle).empty();
}

bool CreateBatchFromWorldPath(World& world, EntityHandle)
{
    World source;
    const EntityHandle sourceEntity = source.CreateHandle(LimitProbeValue{9});
    ClonePlan plan;
    EXPECT_TRUE(source.PlanClone(std::span<const EntityHandle>(&sourceEntity, 1u), plan));
    EntityRemap remap;
    const CloneResult result = world.CreateBatchFromWorld(source, plan, remap);
    if (result != CloneResult::Created)
    {
        EXPECT_EQ(result, CloneResult::NoRoom) << "a clone past the limit gave another cause";
    }
    return result == CloneResult::Created;
}

const CreatePath kCreatePaths[] = {
    {"CreateEntity", &CreateEntityPath},
    {"CreateDirect", &CreateDirectPath},
    {"CreateHandle", &CreateHandlePath},
    {"CreateInArchetypeHandle", &CreateInArchetypeHandlePath},
    {"CreateFromBundleHandle", &CreateFromBundleHandlePath},
    {"CreateFromSignatureHandle", &CreateFromSignatureHandlePath},
    {"CloneEntity", &CloneEntityPath},
    {"CreateBatchHandle", &CreateBatchHandlePath},
    {"CreateBatchHandleWithComponents", &CreateBatchHandleWithComponentsPath},
    {"CreateBatchWithInit", &CreateBatchWithInitPath},
    {"CreateBatchFromBundle", &CreateBatchFromBundlePath},
    {"CreateBatchFromWorld", &CreateBatchFromWorldPath},
};

std::string CreatePathName(const ::testing::TestParamInfo<CreatePath>& info)
{
    return info.param.Name;
}

class WorldEntityLimitCreatePathTest : public ::testing::TestWithParam<CreatePath>
{
};
} // namespace

// Every create path refuses at kTestLimit, adds no entity and leaves the first entity's row alone.
TEST_P(WorldEntityLimitCreatePathTest, IsRefusedAtTheLimitAndWritesNoOtherEntity)
{
    World world;
    WorldTestAccess::SetEntityLimit(world, kTestLimit);
    const EntityHandle first = FillToTheLimit(world);

    EXPECT_FALSE(GetParam().Create(world, first)) << GetParam().Name << " created an entity past kTestLimit";
    EXPECT_EQ(world.GetEntityCount(), kTestLimit);
    ASSERT_NE(world.GetComponent<LimitProbeValue>(first), nullptr) << "the first entity's row moved";
    EXPECT_EQ(world.GetComponent<LimitProbeValue>(first)->Value, kFirstValue)
        << "a create past kTestLimit wrote the first entity's component";
    EXPECT_EQ(world.Query<Read<LimitProbeValue>>().Count(), 1u);
}

INSTANTIATE_TEST_SUITE_P(AllCreatePaths, WorldEntityLimitCreatePathTest, ::testing::ValuesIn(kCreatePaths),
                         &CreatePathName);
