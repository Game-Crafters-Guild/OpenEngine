// A create that cannot get memory is refused: an invalid handle, an empty batch or a refused clone, with the entity
// count, the free list and the Added events as they were, and one error line. ScopedAllocationFault denies one
// allocation size: a slot-table block, a chunk, an Added list, a required default or a preserved component.

#include "ECS/ClonePlan.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/EntityRemap.h"
#include "ECS/Query.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "LogCapture.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "WorldTestAccess.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;
using Memory::Testing::FaultRepeat;
using Memory::Testing::ScopedAllocationFault;

namespace WorldCreateRefusalTestTypes
{
struct RefusalProbe
{
    int32_t Value = 0;
};

// A required column whose default is the only allocation of 1,000 bytes in a create.
struct RefusalWideDefault
{
    std::array<std::uint8_t, 1000> Bytes{};
};

struct RefusalNeedsWide
{
    int32_t Value = 0;
};

// Makes a second archetype that holds RefusalProbe.
struct RefusalSecond
{
    int32_t Value = 0;
};
} // namespace WorldCreateRefusalTestTypes

namespace GameEngine::ECS::Detail
{
template <>
struct RequiredComponents<WorldCreateRefusalTestTypes::RefusalNeedsWide>
{
    using type = TypeList<WorldCreateRefusalTestTypes::RefusalWideDefault>;
};
} // namespace GameEngine::ECS::Detail

namespace
{
using WorldCreateRefusalTestTypes::RefusalNeedsWide;
using WorldCreateRefusalTestTypes::RefusalProbe;
using WorldCreateRefusalTestTypes::RefusalSecond;
using WorldCreateRefusalTestTypes::RefusalWideDefault;

// Blocks 0 to 7 of the slot table hold 16 * (2^8 - 1) slots; block 8 holds the next 4,096.
constexpr std::size_t kReservedSlots = 4080;
constexpr std::size_t kNextSlotBlockSlots = 4096;
constexpr std::size_t kBatchCount = 3;
constexpr int32_t kFirstValue = 7;
// The Added list of a subscribed type holds this many entities and has no spare room.
constexpr std::size_t kPendingAdded = 200;
// Each of a clone's two groups holds this many entities: one group alone fits the Added list's next growth step.
constexpr std::size_t kCloneGroupCount = 150;
// A preserved unknown component with this many properties is the only allocation of its property-list size.
constexpr std::size_t kPreservedProps = 37;

WorldConfig ReservedSlotsConfig()
{
    WorldConfig config;
    config.ExpectedEntityCount = kReservedSlots;
    return config;
}

// The bytes that the slot table asks operator new for when it allocates block 8, also recorded in the test's XML.
std::size_t NextSlotBlockRequestBytes()
{
    const std::size_t bytes = WorldTestAccess::SlotBlockRequestBytes(kNextSlotBlockSlots);
    ::testing::Test::RecordProperty("SlotBlockRequestBytes", bytes);
    return bytes;
}

// Denies the next allocation of one size from Arm to Disarm. A default denial denies nothing.
class AllocationDenial
{
  public:
    AllocationDenial() = default;
    explicit AllocationDenial(std::size_t bytes) : m_Bytes(bytes) {}

    void Arm()
    {
        if (m_Bytes)
            m_Fault.emplace(*m_Bytes, 1u, FaultRepeat::Once);
    }

    // Ends the denial; true when it denied an allocation.
    bool Disarm()
    {
        const bool fired = m_Fault && m_Fault->Fired();
        m_Fault.reset();
        return fired;
    }

  private:
    std::optional<std::size_t> m_Bytes;
    std::optional<ScopedAllocationFault> m_Fault;
};

// One create path: true when it created entities in `world`. It arms `denial` just before the create.
struct CreatePath
{
    const char* Name;
    bool Batch;
    bool AddsRow;
    bool (*Create)(World& world, EntityHandle first, AllocationDenial& denial);
};

bool CreateEntityPath(World& world, EntityHandle, AllocationDenial& denial)
{
    denial.Arm();
    return world.CreateEntity().IsValid();
}

bool CreateDirectPath(World& world, EntityHandle, AllocationDenial& denial)
{
    world.BeginBulkOperations();
    denial.Arm();
    const EntityHandle created = world.CreateDirect();
    world.EndBulkOperations();
    return created.IsValid();
}

bool CreateHandlePath(World& world, EntityHandle, AllocationDenial& denial)
{
    denial.Arm();
    return world.CreateHandle(RefusalProbe{9}).IsValid();
}

bool CreateInArchetypeHandlePath(World& world, EntityHandle, AllocationDenial& denial)
{
    denial.Arm();
    return world.CreateInArchetypeHandle<RefusalProbe>().IsValid();
}

bool CreateFromBundleHandlePath(World& world, EntityHandle, AllocationDenial& denial)
{
    ComponentBundle bundle;
    bundle.Add(RefusalProbe{9});
    denial.Arm();
    return world.CreateFromBundleHandle(bundle).IsValid();
}

bool CreateFromSignatureHandlePath(World& world, EntityHandle, AllocationDenial& denial)
{
    ComponentSignature signature;
    signature.Add(GetComponentTypeId<RefusalProbe>());
    denial.Arm();
    return world.CreateFromSignatureHandle(signature).IsValid();
}

bool CloneEntityPath(World& world, EntityHandle first, AllocationDenial& denial)
{
    denial.Arm();
    return world.CloneEntity(first).IsValid();
}

bool CreateBatchHandlePath(World& world, EntityHandle, AllocationDenial& denial)
{
    denial.Arm();
    return !world.CreateBatchHandle(kBatchCount).empty();
}

bool CreateBatchHandleWithComponentsPath(World& world, EntityHandle, AllocationDenial& denial)
{
    denial.Arm();
    return !world.CreateBatchHandle(kBatchCount, RefusalProbe{9}).empty();
}

bool CreateBatchWithInitPath(World& world, EntityHandle, AllocationDenial& denial)
{
    denial.Arm();
    return !world.CreateBatchWithInit<RefusalProbe>(kBatchCount, [](std::size_t, RefusalProbe&) {}).empty();
}

bool CreateBatchFromBundlePath(World& world, EntityHandle, AllocationDenial& denial)
{
    ComponentBundle bundle;
    bundle.Add(RefusalProbe{9});
    denial.Arm();
    return !world.CreateBatchFromBundle(kBatchCount, bundle).empty();
}

bool CreateBatchFromWorldPath(World& world, EntityHandle, AllocationDenial& denial)
{
    World source;
    const std::vector<EntityHandle> sources = source.CreateBatchHandle(kBatchCount, RefusalProbe{9});
    ClonePlan plan;
    EXPECT_TRUE(source.PlanClone(std::span<const EntityHandle>(sources), plan));
    EntityRemap remap;
    denial.Arm();
    const CloneResult result = world.CreateBatchFromWorld(source, plan, remap);
    if (result != CloneResult::Created)
    {
        EXPECT_EQ(result, CloneResult::NoMemory) << "a clone with no memory gave another cause";
    }
    const bool created = result == CloneResult::Created;
    EXPECT_EQ(created, !remap.GetTargets().empty());
    return created;
}

const std::vector<CreatePath>& AllCreatePaths()
{
    static const std::vector<CreatePath> paths = {
        {"CreateEntity", false, false, &CreateEntityPath},
        {"CreateDirect", false, false, &CreateDirectPath},
        {"CreateHandle", false, true, &CreateHandlePath},
        {"CreateInArchetypeHandle", false, true, &CreateInArchetypeHandlePath},
        {"CreateFromBundleHandle", false, true, &CreateFromBundleHandlePath},
        {"CreateFromSignatureHandle", false, true, &CreateFromSignatureHandlePath},
        {"CloneEntity", false, true, &CloneEntityPath},
        {"CreateBatchHandle", true, false, &CreateBatchHandlePath},
        {"CreateBatchHandleWithComponents", true, true, &CreateBatchHandleWithComponentsPath},
        {"CreateBatchWithInit", true, true, &CreateBatchWithInitPath},
        {"CreateBatchFromBundle", true, true, &CreateBatchFromBundlePath},
        {"CreateBatchFromWorld", true, true, &CreateBatchFromWorldPath},
    };
    return paths;
}

std::vector<CreatePath> PathsThatAddARow()
{
    std::vector<CreatePath> paths;
    std::ranges::copy_if(AllCreatePaths(), std::back_inserter(paths), &CreatePath::AddsRow);
    return paths;
}

std::vector<CreatePath> BatchPaths()
{
    std::vector<CreatePath> paths;
    std::ranges::copy_if(AllCreatePaths(), std::back_inserter(paths), &CreatePath::Batch);
    return paths;
}

std::string CreatePathName(const ::testing::TestParamInfo<CreatePath>& info)
{
    return info.param.Name;
}

// Creates `slots` entities: the first carries kFirstValue, the rest have no component. Returns the rest.
std::vector<EntityHandle> FillSlots(World& world, std::size_t slots, EntityHandle& first)
{
    first = world.CreateHandle(RefusalProbe{kFirstValue});
    std::vector<EntityHandle> rest = world.CreateBatchHandle(slots - 1u);
    EXPECT_EQ(world.GetEntityCount(), slots);
    return rest;
}

bool IsMemoryRefusalLine(const std::string& line)
{
    return line.find("refused an entity") != std::string::npos &&
           line.find("no memory for more entities") != std::string::npos;
}

// Runs `path` with `denial` armed and checks the refusal: no entity, the same free list, one error line, and the
// first entity's component unchanged. Then a create with no denial works.
void ExpectRefusedThenNextCreateWorks(World& world, EntityHandle first, const CreatePath& path,
                                      AllocationDenial& denial, std::vector<std::string>& lines)
{
    const std::size_t entitiesBefore = world.GetEntityCount();
    const std::size_t probesBefore = world.Query<Read<RefusalProbe>>().Count();
    const std::vector<EntityIndex> freeBefore = WorldTestAccess::GetFreeIndices(world);

    bool created = true;
    ASSERT_NO_THROW(created = path.Create(world, first, denial)) << path.Name << " left by an exception";
    EXPECT_TRUE(denial.Disarm()) << path.Name << " did not ask for the denied allocation";
    EXPECT_FALSE(created) << path.Name << " created an entity with no memory for it";
    EXPECT_EQ(world.GetEntityCount(), entitiesBefore);
    EXPECT_EQ(world.Query<Read<RefusalProbe>>().Count(), probesBefore);
    EXPECT_EQ(WorldTestAccess::GetFreeIndices(world), freeBefore) << "the refusal changed the free list";
    ASSERT_NE(world.GetComponent<RefusalProbe>(first), nullptr);
    EXPECT_EQ(world.GetComponent<RefusalProbe>(first)->Value, kFirstValue);
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, &IsMemoryRefusalLine), 1);

    AllocationDenial none;
    EXPECT_TRUE(path.Create(world, first, none)) << "the create after the refusal failed";
}

class WorldCreateRefusalSlotTest : public ::testing::TestWithParam<CreatePath>
{
};

class WorldCreateRefusalChunkTest : public ::testing::TestWithParam<CreatePath>
{
};

class WorldCreateRefusalFreeListTest : public ::testing::TestWithParam<CreatePath>
{
};

class WorldCreateRefusalLifecycleTest : public ::testing::TestWithParam<CreatePath>
{
};

// A single create of RefusalNeedsWide that writes the required RefusalWideDefault column.
struct RequiredColumnPath
{
    const char* Name;
    EntityHandle (*Create)(World& world);
};

EntityHandle CreateInArchetypeNeedsWide(World& world)
{
    return world.CreateInArchetypeHandle<RefusalNeedsWide>();
}

EntityHandle CreateFromBundleNeedsWide(World& world)
{
    ComponentBundle bundle;
    bundle.Add(RefusalNeedsWide{});
    return world.CreateFromBundleHandle(bundle);
}

EntityHandle CreateFromSignatureNeedsWide(World& world)
{
    ComponentSignature signature;
    signature.Add(GetComponentTypeId<RefusalNeedsWide>());
    return world.CreateFromSignatureHandle(signature);
}

const std::vector<RequiredColumnPath>& RequiredColumnPaths()
{
    static const std::vector<RequiredColumnPath> paths = {
        {"CreateInArchetypeHandle", &CreateInArchetypeNeedsWide},
        {"CreateFromBundleHandle", &CreateFromBundleNeedsWide},
        {"CreateFromSignatureHandle", &CreateFromSignatureNeedsWide},
    };
    return paths;
}

std::string RequiredColumnPathName(const ::testing::TestParamInfo<RequiredColumnPath>& info)
{
    return info.param.Name;
}

class WorldCreateRefusalRequiredColumnTest : public ::testing::TestWithParam<RequiredColumnPath>
{
};
} // namespace

// A single create takes a new slot in block 8. A batch takes one free index and two new slots, the second in block 8.
TEST_P(WorldCreateRefusalSlotTest, ASlotTableThatCannotGrowRefusesTheCreate)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world(ReservedSlotsConfig());
    EntityHandle first;
    if (GetParam().Batch)
    {
        const std::vector<EntityHandle> rest = FillSlots(world, kReservedSlots - 1u, first);
        world.DestroyEntityImmediate(rest.back());
    }
    else
    {
        FillSlots(world, kReservedSlots, first);
    }

    AllocationDenial denial(NextSlotBlockRequestBytes());
    ExpectRefusedThenNextCreateWorks(world, first, GetParam(), denial, lines);
}

// The archetype's one chunk is full and it has no spare, so each create needs a new chunk. One free index waits.
TEST_P(WorldCreateRefusalChunkTest, AChunkThatCannotBeAllocatedRefusesTheCreate)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world(ReservedSlotsConfig());
    const EntityHandle freed = world.CreateEntity();
    const EntityHandle first = world.CreateHandle(RefusalProbe{kFirstValue});
    const Archetype* archetype = world.GetEntityArchetype(first);
    const ColumnLayout& layout = archetype->GetTable().GetLayout();
    world.CreateBatchHandle(layout.Capacity - 1u, RefusalProbe{1});
    world.DestroyEntityImmediate(freed);
    ASSERT_EQ(archetype->GetChunkCount(), 1u);
    ASSERT_EQ(archetype->GetEntityCount(), layout.Capacity);

    AllocationDenial denial(layout.AllocationBytes);
    ExpectRefusedThenNextCreateWorks(world, first, GetParam(), denial, lines);
}

// The free list holds the whole batch and the slot table is full to the end of block 7: the batch takes no new
// slot, so a denied block allocation does not refuse it.
TEST_P(WorldCreateRefusalFreeListTest, ABatchThatTheFreeListServesAllocatesNoSlotBlock)
{
    World world(ReservedSlotsConfig());
    EntityHandle first;
    const std::vector<EntityHandle> rest = FillSlots(world, kReservedSlots, first);
    for (std::size_t i = 0; i < kBatchCount; ++i)
        world.DestroyEntityImmediate(rest[i]);

    AllocationDenial denial(NextSlotBlockRequestBytes());
    bool created = false;
    ASSERT_NO_THROW(created = GetParam().Create(world, first, denial)) << GetParam().Name << " left by an exception";
    EXPECT_FALSE(denial.Disarm()) << GetParam().Name << " allocated a slot block that it does not use";
    EXPECT_TRUE(created);
    EXPECT_EQ(world.GetEntityCount(), kReservedSlots);
    EXPECT_TRUE(WorldTestAccess::GetFreeIndices(world).empty());
}

// RefusalProbe is subscribed for lifecycle events and its Added list is full, so each create must grow the list.
TEST_P(WorldCreateRefusalLifecycleTest, AnAddedListThatCannotGrowRefusesTheCreate)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world(ReservedSlotsConfig());
    world.EnableLifecycleEvents(GetComponentTypeId<RefusalProbe>());
    const EntityHandle first = world.CreateHandle(RefusalProbe{kFirstValue});
    ASSERT_EQ(world.CreateBatchHandle(kPendingAdded - 1u, RefusalProbe{1}).size(), kPendingAdded - 1u);

    // A full list of n entities grows to 2n.
    AllocationDenial denial(2u * kPendingAdded * sizeof(EntityHandle));
    ExpectRefusedThenNextCreateWorks(world, first, GetParam(), denial, lines);
    world.SwapLifecycleEvents();
    const std::size_t createdAfter = GetParam().Batch ? kBatchCount : 1u;
    EXPECT_EQ(world.GetAdded<RefusalProbe>().size(), kPendingAdded + createdAfter)
        << "the refused create recorded an Added event";
}

// The create resolves the required column's default before it takes a slot, so a failure there leaves the world
// as it was. The create leaves by std::bad_alloc.
TEST_P(WorldCreateRefusalRequiredColumnTest, ACreateThatCannotCopyARequiredDefaultLeavesTheWorldAsItWas)
{
    World world;
    const EntityHandle existing = world.CreateHandle(RefusalNeedsWide{});
    ASSERT_NE(world.GetComponent<RefusalWideDefault>(existing), nullptr);
    const std::size_t entitiesBefore = world.GetEntityCount();
    const std::vector<EntityIndex> freeBefore = WorldTestAccess::GetFreeIndices(world);

    AllocationDenial denial(sizeof(RefusalWideDefault));
    bool threw = false;
    denial.Arm();
    try
    {
        GetParam().Create(world);
    }
    catch (const std::bad_alloc&)
    {
        threw = true;
    }
    EXPECT_TRUE(denial.Disarm()) << GetParam().Name << " did not copy the required default";
    EXPECT_TRUE(threw);
    EXPECT_EQ(world.GetEntityCount(), entitiesBefore) << "the failed create left an entity";
    EXPECT_EQ(world.Query<Read<RefusalNeedsWide>>().Count(), entitiesBefore);
    EXPECT_EQ(WorldTestAccess::GetFreeIndices(world), freeBefore);
    EXPECT_TRUE(GetParam().Create(world).IsValid()) << "the create after the failure failed";
}

// Every allocation is denied, so the refusal's error line cannot be written. The create still returns an invalid
// handle, and the next refusal writes the line.
TEST(WorldCreateRefusal, ARefusalWhoseLineCannotBeWrittenStaysARefusalAndTheNextOneLogs)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world(ReservedSlotsConfig());
    EntityHandle first;
    FillSlots(world, kReservedSlots, first);
    AllocationDenial nextBlock(NextSlotBlockRequestBytes());

    EntityHandle created;
    bool threw = false;
    {
        const ScopedAllocationFault everything(0, 1u, FaultRepeat::Every);
        try
        {
            created = world.CreateEntity();
        }
        catch (...)
        {
            threw = true;
        }
    }
    EXPECT_FALSE(threw) << "the refusal left the create by an exception";
    EXPECT_FALSE(created.IsValid());
    EXPECT_EQ(world.GetEntityCount(), kReservedSlots);
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, &IsMemoryRefusalLine), 0);

    nextBlock.Arm();
    created = world.CreateEntity();
    EXPECT_TRUE(nextBlock.Disarm());
    EXPECT_FALSE(created.IsValid());
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, &IsMemoryRefusalLine), 1) << "the refusal after the failed line is silent";
}

// A clone of two groups that both hold the subscribed RefusalProbe reserves Added room for both groups at once. The
// list is full at kPendingAdded: one group alone fits its next growth step, and only the sum asks for more.
TEST(WorldCreateRefusal, AClonesAddedReserveCoversEveryGroupThatHoldsTheType)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world;
    world.EnableLifecycleEvents(GetComponentTypeId<RefusalProbe>());
    world.CreateHandle(RefusalProbe{1}, RefusalSecond{1});
    world.CreateHandle(RefusalProbe{kFirstValue});
    ASSERT_EQ(world.CreateBatchHandle(kPendingAdded - 2u, RefusalProbe{1}).size(), kPendingAdded - 2u);
    World source;
    std::vector<EntityHandle> sources = source.CreateBatchHandle(kCloneGroupCount, RefusalProbe{9});
    const std::vector<EntityHandle> second =
        source.CreateBatchHandle(kCloneGroupCount, RefusalProbe{9}, RefusalSecond{9});
    sources.insert(sources.end(), second.begin(), second.end());
    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(std::span<const EntityHandle>(sources), plan));
    const std::size_t entitiesBefore = world.GetEntityCount();
    const std::vector<EntityIndex> freeBefore = WorldTestAccess::GetFreeIndices(world);

    EntityRemap remap;
    CloneResult result = CloneResult::Created;
    {
        const ScopedAllocationFault fault((kPendingAdded + 2u * kCloneGroupCount) * sizeof(EntityHandle), 1u,
                                          FaultRepeat::Once);
        ASSERT_NO_THROW(result = world.CreateBatchFromWorld(source, plan, remap));
        EXPECT_TRUE(fault.Fired()) << "the clone did not reserve Added room for both groups";
    }
    EXPECT_EQ(result, CloneResult::NoMemory);
    EXPECT_TRUE(remap.GetTargets().empty());
    EXPECT_EQ(world.GetEntityCount(), entitiesBefore);
    EXPECT_EQ(WorldTestAccess::GetFreeIndices(world), freeBefore);
    world.SwapLifecycleEvents();
    EXPECT_EQ(world.GetAdded<RefusalProbe>().size(), kPendingAdded) << "the refused clone recorded an Added event";
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, &IsMemoryRefusalLine), 1);

    EXPECT_EQ(world.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);
    EXPECT_EQ(world.GetEntityCount(), entitiesBefore + 2u * kCloneGroupCount);
}

// The copy of preserved unknown components fails at the second entity, after the clone took its slots. The clone
// gives back every slot, row and store entry it made, and the next clone works.
TEST(WorldCreateRefusal, AClonesFailedStoreCopyLeavesTheWorldAsItWas)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
    World world;
    world.EnableLifecycleEvents(GetComponentTypeId<RefusalProbe>());
    const EntityHandle first = world.CreateHandle(RefusalProbe{kFirstValue});
    world.GetUnresolvedComponents().Add(first, PreservedComponent{"Kept", {{"value", "1"}}});
    // The clone takes only free indexes, so the free list comes back in the same order.
    for (const EntityHandle freed : world.CreateBatchHandle(kBatchCount))
        world.DestroyEntityImmediate(freed);

    World source;
    const std::vector<EntityHandle> sources = source.CreateBatchHandle(kBatchCount, RefusalProbe{9});
    PreservedComponent preserved{"Unknown", {}};
    preserved.Props.assign(kPreservedProps, {"key", "value"});
    for (const EntityHandle entity : sources)
        source.GetUnresolvedComponents().Add(entity, preserved);
    ClonePlan plan;
    ASSERT_TRUE(source.PlanClone(std::span<const EntityHandle>(sources), plan));

    const UnresolvedComponentStore& store = *world.TryGetUnresolvedComponents();
    const std::size_t storedBefore = store.Map().size();
    const std::size_t entitiesBefore = world.GetEntityCount();
    const std::size_t probesBefore = world.Query<Read<RefusalProbe>>().Count();
    const std::size_t roomBefore = world.GetEntityRoom();
    const std::vector<EntityIndex> freeBefore = WorldTestAccess::GetFreeIndices(world);
    const auto structuralBefore = world.GetStructuralChangeVersion();
    const std::vector<EntityHandle> aliveBefore = world.GetAliveEntitiesSnapshot();

    EntityRemap remap;
    CloneResult result = CloneResult::Created;
    {
        const ScopedAllocationFault fault(kPreservedProps * sizeof(std::pair<std::string, std::string>), 2u,
                                          FaultRepeat::Once);
        ASSERT_NO_THROW(result = world.CreateBatchFromWorld(source, plan, remap)) << "the failed copy left the clone";
        EXPECT_TRUE(fault.Fired()) << "the clone did not copy the second entity's preserved component";
    }
    EXPECT_EQ(result, CloneResult::NoMemory);
    EXPECT_TRUE(remap.GetTargets().empty());
    EXPECT_EQ(world.GetEntityCount(), entitiesBefore);
    EXPECT_EQ(world.Query<Read<RefusalProbe>>().Count(), probesBefore);
    EXPECT_EQ(world.GetEntityRoom(), roomBefore);
    EXPECT_EQ(WorldTestAccess::GetFreeIndices(world), freeBefore) << "the rollback changed the free list";
    EXPECT_EQ(world.GetAliveEntitiesSnapshot(), aliveBefore) << "the rollback left a target alive";
    EXPECT_EQ(store.Map().size(), storedBefore) << "the rollback left a store entry";
    EXPECT_EQ(world.GetStructuralChangeVersion(), structuralBefore);
    ASSERT_NE(world.GetComponent<RefusalProbe>(first), nullptr);
    EXPECT_EQ(world.GetComponent<RefusalProbe>(first)->Value, kFirstValue);
    world.SwapLifecycleEvents();
    EXPECT_EQ(world.GetAdded<RefusalProbe>().size(), 1u) << "the refused clone recorded an Added event";
    Logger::Log::Flush();
    EXPECT_EQ(std::ranges::count_if(lines, &IsMemoryRefusalLine), 1);

    ASSERT_EQ(world.CreateBatchFromWorld(source, plan, remap), CloneResult::Created);
    EXPECT_EQ(store.Map().size(), storedBefore + kBatchCount);
}

INSTANTIATE_TEST_SUITE_P(AllCreatePaths, WorldCreateRefusalSlotTest, ::testing::ValuesIn(AllCreatePaths()),
                         &CreatePathName);
INSTANTIATE_TEST_SUITE_P(PathsThatAddARow, WorldCreateRefusalChunkTest, ::testing::ValuesIn(PathsThatAddARow()),
                         &CreatePathName);
INSTANTIATE_TEST_SUITE_P(BatchPaths, WorldCreateRefusalFreeListTest, ::testing::ValuesIn(BatchPaths()),
                         &CreatePathName);
INSTANTIATE_TEST_SUITE_P(PathsThatAddARow, WorldCreateRefusalLifecycleTest, ::testing::ValuesIn(PathsThatAddARow()),
                         &CreatePathName);
INSTANTIATE_TEST_SUITE_P(SingleCreates, WorldCreateRefusalRequiredColumnTest, ::testing::ValuesIn(RequiredColumnPaths()),
                         &RequiredColumnPathName);
