// ComponentFieldRegistry::FindByName: the name index follows each registration of a type, and a worker
// thread reads it while the main thread registers. GetLoads: the loads of a module that registered a type.

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ModuleRegistration.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using GameEngine::ECS::ComponentFieldRegistry;
using GameEngine::ECS::ComponentRegistry;
using GameEngine::ECS::ComponentTypeId;
using JobSystem::TaskHandle;
using JobSystem::WorkStealingThreadPool;

namespace
{
// More names than two blocks of the index hold.
constexpr std::size_t kWorkerNames = 300;
constexpr ComponentTypeId kFirstWorkerType = 0x4e414d4557524b00ull;
// The main thread tells the worker about the names in steps of this many. Between two steps, only the
// index orders the worker's reads of the newest records.
constexpr std::size_t kNamesPerStep = 16;

// The names that the main thread registers, and what the worker reports about its lookups.
struct WorkerLookups
{
    std::vector<std::string> Names;
    std::atomic<std::size_t> Registered{0};
    std::atomic<std::size_t> WrongLookups{0};
    std::atomic<bool> Runs{false};
    std::atomic<bool> OnWorker{false};
};

// Looks up each name that the main thread reports as registered. Between those lookups, it looks up a
// name of the same length that no type has: it compares the text of every record, and must give 0.
void LookUpEachNameAsItIsRegistered(WorkerLookups& lookups, std::thread::id mainThread)
{
    lookups.OnWorker.store(std::this_thread::get_id() != mainThread);
    lookups.Runs.store(true, std::memory_order_release);
    std::size_t checked = 0;
    while (checked < kWorkerNames)
    {
        const std::size_t ready = lookups.Registered.load(std::memory_order_acquire);
        for (; checked < ready; ++checked)
        {
            if (ComponentFieldRegistry::FindByName(lookups.Names[checked]) != kFirstWorkerType + checked)
                lookups.WrongLookups.fetch_add(1);
        }
        if (ComponentFieldRegistry::FindByName("Probe.NameIndexWorker9999") != 0)
            lookups.WrongLookups.fetch_add(1);
    }
}

struct RegistryWorkerLookups
{
    std::vector<std::string> Names;
    std::vector<std::string> ShortNames;
    std::vector<ComponentTypeId> TypeIds;
    std::atomic<std::size_t> Registered{0};
    std::atomic<std::size_t> WrongLookups{0};
    std::atomic<bool> Runs{false};
    std::atomic<bool> OnWorker{false};
};

class ScopedRegisteredBlobComponents
{
  public:
    ScopedRegisteredBlobComponents() = default;

    ~ScopedRegisteredBlobComponents()
    {
        for (const ComponentTypeId typeId : m_TypeIds)
        {
            if (typeId != 0)
                ComponentRegistry::UnregisterComponentForTests(typeId);
        }
    }

    ScopedRegisteredBlobComponents(const ScopedRegisteredBlobComponents&) = delete;
    ScopedRegisteredBlobComponents& operator=(const ScopedRegisteredBlobComponents&) = delete;

    void Track(ComponentTypeId typeId)
    {
        if (typeId != 0)
            m_TypeIds.push_back(typeId);
    }

  private:
    std::vector<ComponentTypeId> m_TypeIds;
};

void LookUpEachComponentRegistryName(RegistryWorkerLookups& lookups, std::thread::id mainThread)
{
    lookups.OnWorker.store(std::this_thread::get_id() != mainThread);
    lookups.Runs.store(true, std::memory_order_release);
    std::size_t checked = 0;
    while (checked < kWorkerNames)
    {
        const std::size_t ready = lookups.Registered.load(std::memory_order_acquire);
        for (; checked < ready; ++checked)
        {
            const ComponentTypeId expected = lookups.TypeIds[checked];
            if (expected == 0 || ComponentRegistry::FindByName(lookups.Names[checked]) != expected ||
                ComponentRegistry::FindByName(lookups.ShortNames[checked]) != expected)
            {
                lookups.WrongLookups.fetch_add(1);
            }
        }
        if (ComponentRegistry::FindByName("Probe.ComponentRegistryWorker9999") != 0)
            lookups.WrongLookups.fetch_add(1);
        std::this_thread::yield();
    }
}
} // namespace

TEST(ComponentFieldRegistryNameTest, FindByNameFollowsARenameARemovalAndARegistrationAgain)
{
    constexpr ComponentTypeId kType = 0x4e414d4549445831ull;
    ComponentFieldRegistry::RegisterOwned(kType, {}, "Probe.NameIndexFirst");
    EXPECT_EQ(ComponentFieldRegistry::FindByName("NameIndexFirst"), kType);

    ComponentFieldRegistry::RegisterOwned(kType, {}, "Probe.NameIndexSecond");
    EXPECT_EQ(ComponentFieldRegistry::FindByName("NameIndexFirst"), 0u);
    EXPECT_EQ(ComponentFieldRegistry::FindByName("nameindexsecond"), kType);

    ComponentFieldRegistry::UnregisterForTests(kType);
    EXPECT_EQ(ComponentFieldRegistry::FindByName("NameIndexSecond"), 0u);

    ComponentFieldRegistry::RegisterOwned(kType, {}, "Probe.NameIndexSecond");
    EXPECT_EQ(ComponentFieldRegistry::FindByName("Probe.NameIndexSecond"), kType);
    ComponentFieldRegistry::UnregisterForTests(kType);
}

// The text of a component of a module is in the image of the module, which can be gone before the entry is.
TEST(ComponentFieldRegistryNameTest, ANameOutlivesTheTextThatItWasRegisteredWith)
{
    constexpr ComponentTypeId kType = 0x4e414d4549445833ull;
    std::string text = "Probe.NameOfAModule";
    ComponentFieldRegistry::Register(kType, {}, text);
    const std::string_view name = ComponentFieldRegistry::GetCanonicalName(kType);
    text.assign(text.size(), '#');
    EXPECT_EQ(ComponentFieldRegistry::GetCanonicalName(kType), "Probe.NameOfAModule");

    ComponentFieldRegistry::UnregisterForTests(kType);
    EXPECT_EQ(name, "Probe.NameOfAModule");
}

TEST(ComponentFieldRegistryNameTest, ATypeKeepsTheNumberOfEachLoadOfItsModuleThatRegisteredIt)
{
    using GameEngine::ECS::ActiveRegistrationModuleScope;
    constexpr ComponentTypeId kType = 0x4e414d4549445832ull;
    const auto registerIn = [](std::string_view module, std::uint64_t load)
    {
        const ActiveRegistrationModuleScope scope(module, load);
        ComponentFieldRegistry::RegisterOwned(kType, {}, "Probe.LoadsOfAType");
    };
    const auto loads = []
    {
        const std::span<const std::uint64_t> numbers = ComponentFieldRegistry::GetLoads(kType).Loads;
        return std::vector<std::uint64_t>(numbers.begin(), numbers.end());
    };
    registerIn("LoadsFirst", 1);
    registerIn("LoadsFirst", 1);
    registerIn("LoadsFirst", 3);
    EXPECT_EQ(ComponentFieldRegistry::GetLoads(kType).ModuleId, "LoadsFirst");
    EXPECT_EQ(loads(), (std::vector<std::uint64_t>{1, 3}));

    registerIn("LoadsSecond", 2);
    EXPECT_EQ(ComponentFieldRegistry::GetLoads(kType).ModuleId, "LoadsSecond");
    EXPECT_EQ(loads(), std::vector<std::uint64_t>{2});

    ComponentFieldRegistry::RegisterOwned(kType, {}, "Probe.LoadsOfAType");
    EXPECT_TRUE(ComponentFieldRegistry::GetLoads(kType).ModuleId.empty());
    EXPECT_TRUE(loads().empty());
    ComponentFieldRegistry::UnregisterForTests(kType);
}

// A worker looks up names while the main thread registers more names than two blocks of the index hold.
TEST(ComponentFieldRegistryNameTest, AWorkerFindsEachNameWhileTheMainThreadRegistersPastABlock)
{
    WorkerLookups lookups;
    for (std::size_t i = 0; i < kWorkerNames; ++i)
        lookups.Names.push_back("Probe.NameIndexWorker" + std::to_string(1000 + i));

    WorkStealingThreadPool pool(2);
    ASSERT_FALSE(pool.IsInlineMode());
    const std::thread::id mainThread = std::this_thread::get_id();
    TaskHandle reader = pool.Submit([&lookups, mainThread] { LookUpEachNameAsItIsRegistered(lookups, mainThread); });
    while (!lookups.Runs.load(std::memory_order_acquire))
        std::this_thread::yield();
    for (std::size_t i = 0; i < kWorkerNames; ++i)
    {
        ComponentFieldRegistry::RegisterOwned(kFirstWorkerType + i, {}, lookups.Names[i]);
        if ((i + 1) % kNamesPerStep == 0 || i + 1 == kWorkerNames)
            lookups.Registered.store(i + 1, std::memory_order_release);
    }
    reader.Wait();

    EXPECT_TRUE(lookups.OnWorker.load());
    EXPECT_EQ(lookups.WrongLookups.load(), 0u);
    std::size_t wrongOnMain = 0;
    for (std::size_t i = 0; i < kWorkerNames; ++i)
    {
        if (ComponentFieldRegistry::FindByName(lookups.Names[i]) != kFirstWorkerType + i)
            ++wrongOnMain;
    }
    EXPECT_EQ(wrongOnMain, 0u);
    for (std::size_t i = 0; i < kWorkerNames; ++i)
        ComponentFieldRegistry::UnregisterForTests(kFirstWorkerType + i);
}

// A worker calls ComponentRegistry::FindByName while the main thread registers enough blob
// components to force repeated map rehashes.
TEST(ComponentRegistryNameTest, AWorkerFindsEachBlobNameWhileTheMainThreadRegistersAndRehashes)
{
    RegistryWorkerLookups lookups;
    lookups.Names.reserve(kWorkerNames);
    lookups.ShortNames.reserve(kWorkerNames);
    lookups.TypeIds.assign(kWorkerNames, 0);
    for (std::size_t i = 0; i < kWorkerNames; ++i)
    {
        const std::string shortName = "ComponentRegistryWorker" + std::to_string(1000 + i);
        lookups.Names.push_back("Probe." + shortName);
        lookups.ShortNames.push_back(shortName);
    }

    {
        ScopedRegisteredBlobComponents registeredBlobs;
        WorkStealingThreadPool pool(2);
        ASSERT_FALSE(pool.IsInlineMode());
        const std::thread::id mainThread = std::this_thread::get_id();
        TaskHandle reader =
            pool.Submit([&lookups, mainThread] { LookUpEachComponentRegistryName(lookups, mainThread); });
        while (!lookups.Runs.load(std::memory_order_acquire))
            std::this_thread::yield();

        std::size_t registrationFailures = 0;
        for (std::size_t i = 0; i < kWorkerNames; ++i)
        {
            const ComponentTypeId typeId =
                ComponentRegistry::RegisterBlobComponent(lookups.Names[i], sizeof(std::uint32_t));
            lookups.TypeIds[i] = typeId;
            if (typeId == 0)
                ++registrationFailures;
            else
                registeredBlobs.Track(typeId);
            if ((i + 1) % kNamesPerStep == 0 || i + 1 == kWorkerNames)
                lookups.Registered.store(i + 1, std::memory_order_release);
        }
        reader.Wait();

        EXPECT_EQ(registrationFailures, 0u);
        EXPECT_TRUE(lookups.OnWorker.load());
        EXPECT_EQ(lookups.WrongLookups.load(), 0u);
        std::size_t wrongOnMain = 0;
        for (std::size_t i = 0; i < kWorkerNames; ++i)
        {
            if (ComponentRegistry::FindByName(lookups.ShortNames[i]) != lookups.TypeIds[i])
                ++wrongOnMain;
        }
        EXPECT_EQ(wrongOnMain, 0u);
    }

    EXPECT_EQ(ComponentRegistry::FindByName(lookups.Names.front()), 0u);
    EXPECT_EQ(ComponentRegistry::FindByName(lookups.ShortNames.back()), 0u);
}
