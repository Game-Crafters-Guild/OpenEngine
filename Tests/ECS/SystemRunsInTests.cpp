// A system that declares SystemRunsIn::PlayOnly runs only while its SystemManager runs Play-only systems, which it
// does by default. A system that declares nothing runs either way, and SetAllowedInEditMode lets one Play-only
// system run.

#include <gtest/gtest.h>

#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"

#include <string>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace
{
constexpr float32 kFrameSeconds = 1.0f / 60.0f;

class CountingSystem : public ISystem
{
public:
    CountingSystem(int* updates, const char* name) : m_Updates(updates), m_Name(name) {}
    void Update(World&, float32) override { ++*m_Updates; }
    const char* GetName() const override { return m_Name.c_str(); }

private:
    int* m_Updates;
    std::string m_Name;
};

class PlayOnlySystem : public CountingSystem
{
public:
    static constexpr SystemRunsIn RunsIn = SystemRunsIn::PlayOnly;
    using CountingSystem::CountingSystem;
};

class OtherPlayOnlySystem : public CountingSystem
{
public:
    static constexpr SystemRunsIn RunsIn = SystemRunsIn::PlayOnly;
    using CountingSystem::CountingSystem;
};

// Adds T on the flat path, or through a schedule plan as the engine's modules add their systems.
template <typename T>
void AddCountingSystem(SystemManager& manager, bool planned, int* updates, const char* name)
{
    if (!planned)
    {
        manager.AddSystem<T>(updates, name);
        return;
    }
    SystemScheduleBuilder builder;
    builder.Add<T>(name, SystemPhase::Early, 0, {}, updates, name);
    builder.BuildAndRegisterWithWaves(manager, ScheduleCompleteness::Partial);
}

class SystemRunsInTests : public ::testing::TestWithParam<bool>
{
};
} // namespace

TEST(SystemRunsIn, ASystemRunsInEditAndPlayUnlessItDeclaresPlayOnly)
{
    static_assert(RunsInOf<CountingSystem>() == SystemRunsIn::EditAndPlay);
    static_assert(RunsInOf<PlayOnlySystem>() == SystemRunsIn::PlayOnly);
}

TEST_P(SystemRunsInTests, APlayOnlySystemRunsByDefault)
{
    World world;
    SystemManager manager;
    int updates = 0;
    AddCountingSystem<PlayOnlySystem>(manager, GetParam(), &updates, "PlayOnly");

    manager.Update(world, kFrameSeconds);

    EXPECT_EQ(updates, 1) << "a host that never sets the state runs every system";
}

TEST_P(SystemRunsInTests, APlayOnlySystemWaitsWhilePlayOnlySystemsDoNotRunAndADefaultSystemRuns)
{
    World world;
    SystemManager manager;
    int playOnlyUpdates = 0;
    int defaultUpdates = 0;
    AddCountingSystem<PlayOnlySystem>(manager, GetParam(), &playOnlyUpdates, "PlayOnly");
    manager.AddSystem<CountingSystem>(&defaultUpdates, "Default");

    manager.SetRunPlayOnlySystems(false);
    manager.Update(world, kFrameSeconds);
    EXPECT_EQ(playOnlyUpdates, 0) << "the state is off";
    EXPECT_EQ(defaultUpdates, 1) << "a default system runs while the state is off";

    manager.SetRunPlayOnlySystems(true);
    manager.Update(world, kFrameSeconds);
    EXPECT_EQ(playOnlyUpdates, 1) << "the state is on";
    EXPECT_EQ(defaultUpdates, 2) << "a default system runs while the state is on";
}

TEST_P(SystemRunsInTests, AnAllowedPlayOnlySystemRunsInEditModeUntilItIsTakenBack)
{
    World world;
    SystemManager manager;
    int allowedUpdates = 0;
    int otherUpdates = 0;
    AddCountingSystem<PlayOnlySystem>(manager, GetParam(), &allowedUpdates, "Allowed");
    manager.AddSystem<OtherPlayOnlySystem>(&otherUpdates, "Other");
    manager.SetRunPlayOnlySystems(false);

    ASSERT_TRUE(manager.SetAllowedInEditMode<PlayOnlySystem>(true));
    manager.Update(world, kFrameSeconds);
    EXPECT_EQ(allowedUpdates, 1) << "the allowed system runs while the state is off";
    EXPECT_EQ(otherUpdates, 0) << "another Play-only system still waits";

    ASSERT_TRUE(manager.SetAllowedInEditMode<PlayOnlySystem>(false));
    manager.Update(world, kFrameSeconds);
    EXPECT_EQ(allowedUpdates, 1) << "taken back, the system waits again";
}

INSTANTIATE_TEST_SUITE_P(FlatAndPlanned, SystemRunsInTests, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "Planned" : "Flat"; });
