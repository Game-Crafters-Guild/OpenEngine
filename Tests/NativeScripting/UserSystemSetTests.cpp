// The objects of the user C++ systems: each started world has its own, and they live from the start of the world's
// systems to the stop.
#include <gtest/gtest.h>

#include "AIECS/AiRegistry.h"
#include "Components/Transform.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "GameSDK/System.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "TestUserSystem.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
namespace ns = GameEngine::NativeScripting;

namespace
{
constexpr float kFrameSeconds = 1.0f / 60.0f;

#ifdef _WIN32
// Read through a volatile so the deliberate null write is neither constant-folded nor flagged.
volatile std::uintptr_t g_FaultAddress = 0;
#endif

std::vector<std::string>& Calls()
{
    static std::vector<std::string> calls;
    return calls;
}

// Writes its life into Calls(). `Self` gives each module of a test a struct of its own.
template <class Self>
struct LifeRecorder : ECS::SystemBase
{
    LifeRecorder() { Calls().push_back(std::string("construct ") + Self::kLabel); }
    ~LifeRecorder() { Calls().push_back(std::string("destruct ") + Self::kLabel); }
    void OnStart(ECS::World&) { Calls().push_back(std::string("start ") + Self::kLabel); }
    void OnUpdate(ECS::World&, float) { Calls().push_back(std::string("update ") + Self::kLabel); }
    void OnDestroy(ECS::World&) { Calls().push_back(std::string("destroy ") + Self::kLabel); }
};
struct ProjectSystem : LifeRecorder<ProjectSystem>
{
    static constexpr const char* kLabel = "project";
};
struct PackageSystem : LifeRecorder<PackageSystem>
{
    static constexpr const char* kLabel = "package";
};

// Counts its runs in members, and reports them when its world stops.
struct CountingSystem : ECS::SystemBase
{
    static inline std::vector<std::string> Reports;
    static std::string Report(const ECS::World& world, int updates, int steps, int postSimulations)
    {
        return "world " + std::to_string(world.GetWorldId()) + ": " + std::to_string(updates) + " updates, " +
               std::to_string(steps) + " steps, " + std::to_string(postSimulations) + " post-simulations";
    }

    void OnUpdate(ECS::World&, float) { ++m_Updates; }
    void OnFixedUpdate(ECS::World&, float) { ++m_Steps; }
    void OnPostSimulation(ECS::World&, float) { ++m_PostSimulations; }
    void OnDestroy(ECS::World& world) { Reports.push_back(Report(world, m_Updates, m_Steps, m_PostSimulations)); }

private:
    int m_Updates = 0;
    int m_Steps = 0;
    int m_PostSimulations = 0;
};

class UserSystemSetTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ns::ClearUserSystems();
        Calls().clear();
        CountingSystem::Reports.clear();
    }
    void TearDown() override { ns::ClearUserSystems(); }
};
} // namespace

TEST_F(UserSystemSetTests, MembersStartFreshAtEachPlay)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<CountingSystem>("CountingSystem")));
    ECS::World world;
    for (const int frames : {3, 2})
    {
        ns::StartUserSystems(world);
        for (int frame = 0; frame < frames; ++frame)
            ns::RunFrame(world);
        ns::StopUserSystems(world);
    }
    EXPECT_EQ(CountingSystem::Reports, (std::vector<std::string>{CountingSystem::Report(world, 3, 3, 3),
                                                                 CountingSystem::Report(world, 2, 2, 2)}));
}

namespace
{
// Reports what a member without an initializer holds at the start, then leaves other values in it for the next Play.
struct HasMembersWithoutInitializer : ECS::SystemBase
{
    static inline std::vector<std::ptrdiff_t> NotZeroAtStart;
    void OnStart(ECS::World&)
    {
        NotZeroAtStart.push_back(std::ranges::count_if(m_Values, [](int value) { return value != 0; }));
        m_Values.fill(7);
    }

private:
    std::array<int, 4096> m_Values;
};
} // namespace

TEST_F(UserSystemSetTests, AMemberWithoutAnInitializerIsZeroAtEachPlay)
{
    HasMembersWithoutInitializer::NotZeroAtStart.clear();
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<HasMembersWithoutInitializer>("NoInitializer")));
    ECS::World world;
    for (int play = 0; play < 3; ++play)
    {
        ns::StartUserSystems(world);
        ns::StopUserSystems(world);
    }
    EXPECT_EQ(HasMembersWithoutInitializer::NotZeroAtStart, (std::vector<std::ptrdiff_t>{0, 0, 0}));
}

TEST_F(UserSystemSetTests, TwoStartedWorldsBothStepWithTheirOwnMembers)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<CountingSystem>("CountingSystem")));
    ECS::World first, second;
    ns::StartUserSystems(first);
    ns::StartUserSystems(second);
    ns::RunFrame(first);
    ns::RunFrame(second);
    ns::RunFrame(first);
    ns::StopUserSystems(first);
    ns::RunFrame(second);
    ns::RunFrame(second);
    ns::StopUserSystems(second);
    EXPECT_EQ(CountingSystem::Reports, (std::vector<std::string>{CountingSystem::Report(first, 2, 2, 2),
                                                                 CountingSystem::Report(second, 3, 3, 3)}));
}

namespace
{
// A base of the game's own that has the ForEach and the state of its systems.
template <class Self>
struct Strolling : ECS::EntitySystem<Self>
{
    void ForEach(Components::Transform& transform, float dt)
    {
        m_Walked += dt;
        transform.Position.X = m_Walked;
    }

private:
    float m_Walked = 0.0f;
};
struct Hiker : Strolling<Hiker>
{
};

ECS::EntityHandle CreateAtTheOrigin(ECS::World& world)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::Transform{});
    return entity;
}
} // namespace

// Registered as the build does it for a header. The members of the base are the system's own, too.
TEST_F(UserSystemSetTests, ASystemKeepsTheStateOfItsOwnBaseForEachWorld)
{
    ASSERT_TRUE(ECS::Detail::RegisterSystem<Hiker>("Hiker"));
    ECS::World first, second;
    const ECS::EntityHandle inFirst = CreateAtTheOrigin(first);
    const ECS::EntityHandle inSecond = CreateAtTheOrigin(second);
    ns::StartUserSystems(first);
    ns::StartUserSystems(second);
    ns::TickUserSystems(first, 0.25f);
    ns::TickUserSystems(second, 0.125f);
    ns::TickUserSystems(first, 0.25f);
    EXPECT_DOUBLE_EQ(first.GetComponent<Components::Transform>(inFirst)->Position.X, 0.5);
    EXPECT_DOUBLE_EQ(second.GetComponent<Components::Transform>(inSecond)->Position.X, 0.125);

    ns::StopUserSystems(first);
    ns::StartUserSystems(first);
    ns::TickUserSystems(first, 0.25f);
    ns::TickUserSystems(second, 0.125f);
    EXPECT_DOUBLE_EQ(first.GetComponent<Components::Transform>(inFirst)->Position.X, 0.25) << "a new Play starts at 0";
    EXPECT_DOUBLE_EQ(second.GetComponent<Components::Transform>(inSecond)->Position.X, 0.25);
    ns::StopUserSystems(first);
    ns::StopUserSystems(second);
}

// An engine system asks this as its play gate, for the world that it updates.
TEST_F(UserSystemSetTests, EachWorldTellsIfItsOwnSystemsAreStarted)
{
    ECS::World first, second;
    EXPECT_FALSE(ns::AreUserSystemsStarted(first));
    ns::StartUserSystems(first);
    EXPECT_TRUE(ns::AreUserSystemsStarted(first));
    EXPECT_FALSE(ns::AreUserSystemsStarted(second));
    ns::StartUserSystems(second);
    EXPECT_TRUE(ns::AreUserSystemsStarted(first));
    EXPECT_TRUE(ns::AreUserSystemsStarted(second));
    ns::StopUserSystems(first);
    EXPECT_FALSE(ns::AreUserSystemsStarted(first));
    EXPECT_TRUE(ns::AreUserSystemsStarted(second));
}

// The completed tick of one world waits for the post simulation of that world, whatever another world does.
TEST_F(UserSystemSetTests, EachWorldKeepsItsOwnPendingPostSimulation)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<CountingSystem>("CountingSystem")));
    ECS::World first, second;
    ns::StartUserSystems(first);
    ns::StartUserSystems(second);
    ns::TickUserSystems(first, kFrameSeconds);
    ns::TickUserSystems(second, kFrameSeconds);
    EXPECT_TRUE(ns::PostSimulateUserSystems(first));
    EXPECT_FALSE(ns::PostSimulateUserSystems(first));
    EXPECT_TRUE(ns::PostSimulateUserSystems(second));
}

TEST_F(UserSystemSetTests, ASystemLivesFromTheStartOfItsWorldToTheStop)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
    EXPECT_TRUE(Calls().empty()) << "a registration makes no object";
    ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, kFrameSeconds);
    ns::StopUserSystems(world);
    EXPECT_EQ(Calls(), (std::vector<std::string>{"construct project", "start project", "update project",
                                                 "destroy project", "destruct project"}));
    ns::StopUserSystems(world);
    EXPECT_EQ(Calls().size(), 5u) << "a second stop runs nothing";
}

TEST_F(UserSystemSetTests, ATickOfAWorldThatIsNotStartedRunsNothingAndSaysSoOnce)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<CountingSystem>("CountingSystem")));
    ECS::World started, notStarted, alsoNotStarted;
    ns::StartUserSystems(started);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        for (int frame = 0; frame < 2; ++frame)
        {
            ns::RunFrame(notStarted);
            ns::RunFrame(alsoNotStarted);
        }
        Logger::Log::Flush();
    }
    ns::StopUserSystems(started);
    ns::StopUserSystems(notStarted);
    EXPECT_EQ(CountingSystem::Reports, std::vector<std::string>{CountingSystem::Report(started, 0, 0, 0)});
    ASSERT_EQ(lines.size(), 2u) << "one line for each world, also when their ticks alternate";
    EXPECT_NE(lines[0].find("Call StartUserSystems for the world first"), std::string::npos) << lines[0];
}

TEST_F(UserSystemSetTests, ASecondStartKeepsTheSystemsThatRun)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
    ECS::World world;
    ns::StartUserSystems(world);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ns::StartUserSystems(world);
        Logger::Log::Flush();
    }
    EXPECT_EQ(Calls(), (std::vector<std::string>{"construct project", "start project"}));
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("Call StopUserSystems first"), std::string::npos) << lines[0];
}

// LoadModule clears a module before it maps the new library, so the objects go while the code of the old one is there.
TEST_F(UserSystemSetTests, AReloadEndsTheSystemsOfItsModuleInEachWorld)
{
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Project", ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", ECS::DescribeUserSystem<PackageSystem>("PackageSystem")));
    ECS::World first, second;
    ns::StartUserSystems(first);
    ns::StartUserSystems(second);
    Calls().clear();
    ns::ClearUserSystems("Package");
    EXPECT_EQ(Calls(), (std::vector<std::string>{"destroy package", "destruct package", "destroy package",
                                                 "destruct package"}));

    // The new build of the package registers its types. They run in a world from its next start.
    Calls().clear();
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", ECS::DescribeUserSystem<PackageSystem>("PackageSystem")));
        Logger::Log::Flush();
    }
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("'PackageSystem'"), std::string::npos) << lines[0];
    ns::TickUserSystems(first, kFrameSeconds);
    EXPECT_EQ(Calls(), (std::vector<std::string>{"update project"}));
    ns::StopUserSystems(first);
    Calls().clear();
    ns::StartUserSystems(first);
    EXPECT_EQ(Calls(), (std::vector<std::string>{"construct package", "construct project", "start package",
                                                 "start project"}));
}

// The registrars of a new build run before the engine refuses it. Its types leave before its library is unmapped, and
// the engine then loads the last build again.
TEST_F(UserSystemSetTests, ARefusedBuildLeavesNoObjectAndTheLastBuildRunsFromTheNextStart)
{
    const ns::UserSystemType lastBuild = ECS::DescribeUserSystem<PackageSystem>("PackageSystem");
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", lastBuild));
    ECS::World world;
    ns::StartUserSystems(world);

    ns::ClearUserSystems("Package");
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", ECS::DescribeUserSystem<ProjectSystem>("OfTheRefusedBuild")));
    ns::ClearUserSystems("Package");
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", lastBuild));
    EXPECT_EQ(std::count(Calls().begin(), Calls().end(), "construct package"), 1);
    EXPECT_EQ(std::count(Calls().begin(), Calls().end(), "destruct package"), 1);

    Calls().clear();
    ns::TickUserSystems(world, kFrameSeconds);
    ns::StopUserSystems(world);
    EXPECT_TRUE(Calls().empty()) << Calls().front();
    ns::StartUserSystems(world);
    EXPECT_EQ(Calls(), (std::vector<std::string>{"construct package", "start package"}));
}

// A callback that a system gave to a button holds the object, and OnDestroy takes it back. So a system that got OnStart
// always gets OnDestroy: OnDestroy takes the world, and the objects of a world that is gone stay in memory.
TEST_F(UserSystemSetTests, ASystemThatGotOnStartAlwaysGetsOnDestroy)
{
    const std::vector<std::string> ended{"destroy project", "destruct project"};
    auto world = std::make_unique<ECS::World>();
    const auto start = [&world]
    {
        ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Project", ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
        ns::StartUserSystems(*world);
        Calls().clear();
    };
    start();
    ns::StopUserSystems(*world);
    EXPECT_EQ(Calls(), ended) << "a stop";
    ns::ClearUserSystems();
    start();
    ns::ClearUserSystems("Project");
    EXPECT_EQ(Calls(), ended) << "a reload";
    ns::ClearUserSystems();
    start();
    ns::ClearUserSystems();
    EXPECT_EQ(Calls(), ended) << "a clear of every module";

    start();
    world.reset();
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        ns::ClearUserSystems("Project");
        ns::ClearUserSystems();
        Logger::Log::Flush();
    }
    EXPECT_TRUE(Calls().empty()) << Calls().front();
    ASSERT_EQ(lines.size(), 1u) << "only the objects that are left behind give a line";
    EXPECT_NE(lines[0].find("Call StopUserSystems before a world is destroyed"), std::string::npos) << lines[0];
}

namespace
{
// Registers a name in its constructor, as a system that owns the AI names of its module does.
struct RegistersAName : ECS::SystemBase
{
    static constexpr const char* kEvent = "UserSystemSetTests.AName";
    static inline uint16 EventId = 0;
    RegistersAName() { EventId = AIECS::AiRegistry::Get().RegisterEventType(kEvent); }
};
} // namespace

// A constructor runs at the start of a world, and what it registers belongs to its module as during the load: a reload
// takes the name back, and the new build gets it.
TEST_F(UserSystemSetTests, WhatAConstructorRegistersBelongsToItsModule)
{
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    ECS::World world;
    for (const uint64 generation : {1u, 2u})
    {
        ns::ClearUserSystems("Package");
        ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", ECS::DescribeUserSystem<RegistersAName>("RegistersAName"),
                                                 generation));
        registry.RetireSupersededModuleRegistrations("Package", generation);
        EXPECT_EQ(registry.FindEventType(RegistersAName::kEvent), AIECS::AiRegistry::kNoId)
            << "before the start of generation " << generation;
        RegistersAName::EventId = AIECS::AiRegistry::kNoId;
        ns::StartUserSystems(world);
        EXPECT_NE(RegistersAName::EventId, AIECS::AiRegistry::kNoId) << "generation " << generation;
        EXPECT_FALSE(ECS::GetActiveRegistrationModule().IsSet()) << "the module's stamp ends with the constructor";
        ns::StopUserSystems(world);
        registry.RetireSupersededModuleRegistrations("Package", generation);
        EXPECT_NE(registry.FindEventType(RegistersAName::kEvent), AIECS::AiRegistry::kNoId)
            << "the name is of the load " << generation;
    }
    registry.RetireSupersededModuleRegistrations("Package", 3u);
}

namespace
{
// Stops its world in OnStart or in OnUpdate, and uses its members after that.
struct StopsItsWorld : LifeRecorder<StopsItsWorld>
{
    static constexpr const char* kLabel = "stopper";
    static constexpr int Order = -1;
    static inline bool StopsInOnStart = false;
    void OnStart(ECS::World& world)
    {
        if (StopsInOnStart)
            Stop(world);
    }
    void OnUpdate(ECS::World& world, float) { Stop(world); }

  private:
    void Stop(ECS::World& world)
    {
        ns::StopUserSystems(world);
        Calls().push_back(m_AfterStop);
    }

    std::string m_AfterStop = "the hook of the stopper goes on after the stop";
};
} // namespace

TEST_F(UserSystemSetTests, AStopInAHookLeavesTheOtherSystemsOutAndTheObjectsGoAfterTheHook)
{
    const std::vector<std::string> ended{"destroy stopper", "destroy project",
                                         "the hook of the stopper goes on after the stop", "destruct stopper",
                                         "destruct project"};
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<StopsItsWorld>("StopsItsWorld")));
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
    ECS::World world;
    StopsItsWorld::StopsInOnStart = false;
    ns::StartUserSystems(world);
    Calls().clear();
    ns::TickUserSystems(world, kFrameSeconds);
    EXPECT_FALSE(ns::AreUserSystemsStarted(world));
    EXPECT_FALSE(ns::PostSimulateUserSystems(world));
    EXPECT_EQ(Calls(), ended) << "a stop in OnUpdate";

    StopsItsWorld::StopsInOnStart = true;
    Calls().clear();
    ns::StartUserSystems(world);
    EXPECT_FALSE(ns::AreUserSystemsStarted(world));
    ASSERT_EQ(Calls().size(), 2u + ended.size()) << "two constructors, then the end";
    EXPECT_TRUE(std::equal(ended.begin(), ended.end(), Calls().begin() + 2)) << "a stop in OnStart";
}

namespace
{
// Ends the game while the world still makes its systems.
struct StopsItsWorldInItsConstructor : LifeRecorder<StopsItsWorldInItsConstructor>
{
    static constexpr const char* kLabel = "early stopper";
    static constexpr int Order = -1;
    static inline ECS::World* World = nullptr;
    StopsItsWorldInItsConstructor() { ns::StopUserSystems(*World); }
};
} // namespace

TEST_F(UserSystemSetTests, AStopInAConstructorMakesNoOtherSystem)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<StopsItsWorldInItsConstructor>("EarlyStopper")));
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
    ECS::World world;
    StopsItsWorldInItsConstructor::World = &world;
    ns::StartUserSystems(world);
    EXPECT_FALSE(ns::AreUserSystemsStarted(world));
    EXPECT_EQ(Calls(), (std::vector<std::string>{"construct early stopper", "destruct early stopper"}));
}

namespace
{
// Ends the game when its module unloads.
struct StopsItsWorldAtItsEnd : LifeRecorder<StopsItsWorldAtItsEnd>
{
    static constexpr const char* kLabel = "last stopper";
    static constexpr int Order = -1;
    void OnDestroy(ECS::World& world)
    {
        LifeRecorder::OnDestroy(world);
        ns::StopUserSystems(world);
    }
};
} // namespace

TEST_F(UserSystemSetTests, AStopInOnDestroyGivesNoSystemASecondOnDestroy)
{
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", ECS::DescribeUserSystem<StopsItsWorldAtItsEnd>("LastStopper")));
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", ECS::DescribeUserSystem<PackageSystem>("PackageSystem")));
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Project", ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
    ECS::World world;
    ns::StartUserSystems(world);
    Calls().clear();
    ns::ClearUserSystems("Package");
    EXPECT_FALSE(ns::AreUserSystemsStarted(world));
    EXPECT_EQ(Calls(), (std::vector<std::string>{"destroy last stopper", "destroy package", "destroy project",
                                                 "destruct last stopper", "destruct package", "destruct project"}));
}

namespace
{
// Ends or starts a second world when its first world ends, as a host that ends its client does.
struct ActsOnAnotherWorldAtItsEnd : LifeRecorder<ActsOnAnotherWorldAtItsEnd>
{
    static constexpr const char* kLabel = "host";
    static constexpr int Order = -1;
    static inline void (*Act)() = nullptr;
    static inline std::unique_ptr<ECS::World> Other;
    void OnDestroy(ECS::World& world)
    {
        LifeRecorder::OnDestroy(world);
        if (const auto act = std::exchange(Act, nullptr))
            act();
    }
};

// Runs `unload` while two worlds run. The first OnDestroy stops the second world and destroys it.
std::vector<std::string> CallsOfAnUnloadThatEndsAnotherWorld(void (*unload)())
{
    ns::ClearUserSystems();
    EXPECT_TRUE(ns::RegisterUserSystemTypeIn("Package", ECS::DescribeUserSystem<ActsOnAnotherWorldAtItsEnd>("Host")));
    EXPECT_TRUE(ns::RegisterUserSystemTypeIn("Project", ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
    ECS::World world;
    ActsOnAnotherWorldAtItsEnd::Other = std::make_unique<ECS::World>();
    ns::StartUserSystems(world);
    ns::StartUserSystems(*ActsOnAnotherWorldAtItsEnd::Other);
    ActsOnAnotherWorldAtItsEnd::Act = []
    {
        ns::StopUserSystems(*ActsOnAnotherWorldAtItsEnd::Other);
        ActsOnAnotherWorldAtItsEnd::Other.reset();
    };
    Calls().clear();
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        unload();
        Logger::Log::Flush();
    }
    EXPECT_TRUE(lines.empty()) << lines.front();
    const std::vector<std::string> calls = Calls();
    ns::StopUserSystems(world);
    return calls;
}
} // namespace

TEST_F(UserSystemSetTests, AnUnloadLeavesNoObjectInAWorldThatAnOnDestroyEnds)
{
    EXPECT_EQ(CallsOfAnUnloadThatEndsAnotherWorld([] { ns::ClearUserSystems("Package"); }),
              (std::vector<std::string>{"destroy host", "destroy host", "destroy project", "destruct host",
                                        "destruct project", "destruct host"}))
        << "one module: the project's system in the first world goes on";
    EXPECT_EQ(CallsOfAnUnloadThatEndsAnotherWorld([] { ns::ClearUserSystems(); }),
              (std::vector<std::string>{"destroy host", "destroy host", "destroy project", "destruct host",
                                        "destruct project", "destroy project", "destruct host", "destruct project"}))
        << "every module";
}

TEST_F(UserSystemSetTests, AWorldThatAnUnloadStartsRunsNoSystemOfTheUnloadedModule)
{
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Package", ECS::DescribeUserSystem<ActsOnAnotherWorldAtItsEnd>("Host")));
    ASSERT_TRUE(ns::RegisterUserSystemTypeIn("Project", ECS::DescribeUserSystem<ProjectSystem>("ProjectSystem")));
    ECS::World world;
    ActsOnAnotherWorldAtItsEnd::Other = std::make_unique<ECS::World>();
    ActsOnAnotherWorldAtItsEnd::Act = [] { ns::StartUserSystems(*ActsOnAnotherWorldAtItsEnd::Other); };
    ns::StartUserSystems(world);
    ns::ClearUserSystems("Package");
    Calls().clear();
    ns::TickUserSystems(*ActsOnAnotherWorldAtItsEnd::Other, kFrameSeconds);
    EXPECT_EQ(Calls(), std::vector<std::string>{"update project"});
    ns::ClearUserSystems();
    ActsOnAnotherWorldAtItsEnd::Other.reset();
}

namespace
{
// Clears its world in its first run of a step that has two of them, or in its late hook, as a scene change does.
struct ClearsItsWorld : ECS::SystemBase
{
    static constexpr int Order = -1;
    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(120.0);
    static inline bool ClearsInTheStep = false;
    void OnFixedUpdate(ECS::World& world, float)
    {
        Calls().push_back("step of the clearer");
        if (ClearsInTheStep)
            world.Clear();
    }
    void OnPostSimulation(ECS::World& world, float)
    {
        Calls().push_back("late hook of the clearer");
        world.Clear();
    }
};
struct RunsAfterTheClearer : ECS::SystemBase
{
    void OnFixedUpdate(ECS::World&, float) { Calls().push_back("step after the clearer"); }
    void OnPostSimulation(ECS::World&, float) { Calls().push_back("late hook after the clearer"); }
};
} // namespace

TEST_F(UserSystemSetTests, NoHookOfTheFrameRunsOnAWorldThatAHookCleared)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<ClearsItsWorld>("ClearsItsWorld")));
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<RunsAfterTheClearer>("RunsAfterTheClearer")));
    ECS::World world;
    ns::StartUserSystems(world);
    ClearsItsWorld::ClearsInTheStep = true;
    ns::RunFrame(world);
    EXPECT_EQ(Calls(), std::vector<std::string>{"step of the clearer"});

    Calls().clear();
    ClearsItsWorld::ClearsInTheStep = false;
    ns::RunFrame(world);
    EXPECT_EQ(Calls(), (std::vector<std::string>{"step of the clearer", "step of the clearer", "step after the clearer",
                                                 "late hook of the clearer"}));
}

namespace
{
struct ThrowsInItsConstructor : ECS::SystemBase
{
    ThrowsInItsConstructor() { throw std::runtime_error("no save file"); }
    void OnUpdate(ECS::World&, float) { Calls().push_back("update thrower"); }
};
} // namespace

TEST_F(UserSystemSetTests, ASystemWhoseConstructorThrowsLeavesTheOthersRunning)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<ThrowsInItsConstructor>("ThrowsInItsConstructor")));
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<CountingSystem>("CountingSystem")));
    ECS::World world;
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        ns::StartUserSystems(world);
        Logger::Log::Flush();
    }
    ns::RunFrame(world);
    ns::StopUserSystems(world);
    EXPECT_TRUE(Calls().empty());
    EXPECT_EQ(CountingSystem::Reports, std::vector<std::string>{CountingSystem::Report(world, 1, 1, 1)});
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("'ThrowsInItsConstructor'"), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("no save file"), std::string::npos) << lines[0];
}

TEST_F(UserSystemSetTests, ARecordWithoutItsTwoFunctionsIsRefused)
{
    const ns::UserSystemType complete = ECS::DescribeUserSystem<CountingSystem>("CountingSystem");
    ns::UserSystemType withoutCreate = complete, withoutDestroy = complete;
    withoutCreate.Create = nullptr;
    withoutDestroy.Destroy = nullptr;
    EXPECT_FALSE(ns::RegisterUserSystemType(withoutCreate));
    EXPECT_FALSE(ns::RegisterUserSystemType(withoutDestroy));
    EXPECT_TRUE(ns::RegisterUserSystemType(complete)) << "a refused record leaves its struct free";
}

#ifdef _WIN32
namespace
{
struct FaultsInOneWorld : ECS::SystemBase
{
    static inline uint64 FaultyWorldId = 0;
    FaultsInOneWorld() { Calls().push_back("construct"); }
    ~FaultsInOneWorld() { Calls().push_back("destruct"); }
    void OnUpdate(ECS::World& world, float)
    {
        Calls().push_back("update " + std::to_string(world.GetWorldId()));
        if (world.GetWorldId() == FaultyWorldId)
            *reinterpret_cast<volatile int*>(g_FaultAddress) = 0x0BADC0DE; // access violation
    }
};
} // namespace

// The faulty object stays, because its state is not known. The next start of its world makes a new one.
TEST_F(UserSystemSetTests, AHardFaultInOneWorldLeavesTheSystemOfTheOtherWorldRunning)
{
    ASSERT_TRUE(ns::RegisterUserSystemType(ECS::DescribeUserSystem<FaultsInOneWorld>("FaultsInOneWorld")));
    ECS::World faulty, healthy;
    FaultsInOneWorld::FaultyWorldId = faulty.GetWorldId();
    ns::StartUserSystems(faulty);
    ns::StartUserSystems(healthy);
    const std::string faultyUpdate = "update " + std::to_string(faulty.GetWorldId());
    const std::string healthyUpdate = "update " + std::to_string(healthy.GetWorldId());
    for (int frame = 0; frame < 2; ++frame)
    {
        ns::TickUserSystems(faulty, kFrameSeconds);
        ns::TickUserSystems(healthy, kFrameSeconds);
    }
    EXPECT_EQ(Calls(),
              (std::vector<std::string>{"construct", "construct", faultyUpdate, healthyUpdate, healthyUpdate}));

    ns::StopUserSystems(faulty);
    FaultsInOneWorld::FaultyWorldId = 0;
    ns::StartUserSystems(faulty);
    Calls().clear();
    ns::TickUserSystems(faulty, kFrameSeconds);
    EXPECT_EQ(Calls(), (std::vector<std::string>{faultyUpdate}));
}
#endif
