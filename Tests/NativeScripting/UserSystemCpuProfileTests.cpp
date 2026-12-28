// Each user C++ system has a CPU profiler row named after it, under the row of the hook that called it
// (UserSystems.OnUpdate and the others). The profiler lives in Engine.dll; this executable links Engine
// only, so a row seen here is a row that get_cpu_profiler and the CPU Profiler panel read.
#include <gtest/gtest.h>

#include "Core/CpuProfiler.h"
#include "ECS/Entity.h"
#include "ECS/SimulationClock.h"
#include "ECS/World.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "TestUserSystem.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

using namespace GameEngine;
namespace ns = GameEngine::NativeScripting;
using Profiling::CpuProfiler;

namespace
{
// A system whose name is a buffer the test owns, as a user module owns the name of its system.
class BufferNamedSystem : public ns::IUserSystem
{
  public:
    // `type` gives the hooks that the system declares.
    explicit BufferNamedSystem(const char* name, ns::UserSystemType type = {.HasPostSimulation = true})
    {
        std::strncpy(NameBuffer.data(), name, NameBuffer.size() - 1);
        type.Name = NameBuffer.data();
        m_Registration.emplace(*this, type);
    }
    void OnStart(ECS::World&) override {}
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}

    std::array<char, 32> NameBuffer{};

  private:
    std::optional<ns::ScopedUserSystem> m_Registration;
};

class UserSystemCpuProfile : public ::testing::Test
{
  protected:
    void SetUp() override
    {
#if !GE_ENABLE_CPU_PROFILING
        GTEST_SKIP() << "the CPU profiler is compiled out (ENABLE_CPU_PROFILING=OFF)";
#endif
        ns::ClearUserSystems();
        CpuProfiler& profiler = CpuProfiler::Get();
        profiler.SetEnabled(true);
        profiler.ClearFrameHistory();
        // The first frame boundary anchors the main thread; the second leaves no row of an earlier test readable.
        profiler.BeginFrame();
        profiler.BeginFrame();
    }

    void TearDown() override
    {
        CpuProfiler& profiler = CpuProfiler::Get();
        profiler.SetEnabled(false);
        profiler.ClearFrameHistory();
        ns::ClearUserSystems();
    }

    // Closes the frame the systems ran in and returns its call tree, as get_cpu_profiler reads it.
    static std::vector<CpuProfiler::TreeRow> CloseFrame()
    {
        CpuProfiler::Get().BeginFrame();
        std::vector<CpuProfiler::TreeRow> tree;
        CpuProfiler::Get().CopyFrameTree(tree);
        return tree;
    }

    // The names of the rows one level under the row named `parent`.
    static std::vector<std::string> ChildrenOf(const std::vector<CpuProfiler::TreeRow>& tree, std::string_view parent)
    {
        std::vector<std::string> children;
        const auto row = std::find_if(tree.begin(), tree.end(), [parent](const auto& r) { return r.name == parent; });
        if (row == tree.end())
            return children;
        for (auto child = row + 1; child != tree.end() && child->depth > row->depth; ++child)
        {
            if (child->depth == row->depth + 1)
                children.push_back(child->name);
        }
        std::sort(children.begin(), children.end());
        return children;
    }
};
} // namespace

TEST_F(UserSystemCpuProfile, EachSystemHasARowUnderItsHook)
{
    BufferNamedSystem player("PlayerInput"), camera("CameraRig");
    ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 1.0f / 60.0f);
    ns::PostSimulateUserSystems(world);
    ns::StopUserSystems(world);

    const std::vector<CpuProfiler::TreeRow> tree = CloseFrame();
    const std::vector<std::string> expected{"CameraRig", "PlayerInput"};
    EXPECT_EQ(ChildrenOf(tree, "UserSystems.OnStart"), expected);
    EXPECT_EQ(ChildrenOf(tree, "UserSystems.OnUpdate"), expected);
    EXPECT_EQ(ChildrenOf(tree, "UserSystems.OnPostSimulation"), expected);
    EXPECT_EQ(ChildrenOf(tree, "UserSystems.OnDestroy"), expected);
}

// The late hook calls only the systems that declare it, so only they have a row under it.
TEST_F(UserSystemCpuProfile, ASystemWithNoLateHookHasNoLateRow)
{
    BufferNamedSystem late("PlayerInput");
    BufferNamedSystem early("CameraRig", {.HasPostSimulation = false});
    ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 1.0f / 60.0f);
    ns::PostSimulateUserSystems(world);

    const std::vector<CpuProfiler::TreeRow> tree = CloseFrame();
    EXPECT_EQ(ChildrenOf(tree, "UserSystems.OnPostSimulation"), std::vector<std::string>{"PlayerInput"});
    ns::StopUserSystems(world);
}

// A step calls only the systems that declare OnFixedUpdate and whose rate runs in it, so only they have a row.
TEST_F(UserSystemCpuProfile, OnlyASystemThatRunsInTheStepHasAFixedUpdateRow)
{
    BufferNamedSystem everyStep("PlayerMotor", {.HasFixedUpdate = true});
    BufferNamedSystem everySecondStep(
        "AiThink", {.HasFixedUpdate = true, .FixedUpdateRate = ECS::SystemRate::EveryNRuns(2u)});
    BufferNamedSystem noFixedUpdate("CameraRig");
    ECS::World world;
    ns::StartUserSystems(world);
    ECS::SimulationClock& clock = world.GetSimulationClock();
    clock.Advance(clock.GetFixedDeltaSeconds());
    ASSERT_TRUE(clock.BeginStep());
    ns::TickUserSimulationSystems(world);

    const std::vector<CpuProfiler::TreeRow> tree = CloseFrame();
    EXPECT_EQ(ChildrenOf(tree, "UserSystems.OnFixedUpdate"), std::vector<std::string>{"PlayerMotor"});
    ns::StopUserSystems(world);
}

// A step ends for the systems after the one that clears the world, so they have no row.
TEST_F(UserSystemCpuProfile, ASystemAfterAClearOfTheWorldHasNoFixedUpdateRow)
{
    struct ClearsTheWorld : BufferNamedSystem
    {
        using BufferNamedSystem::BufferNamedSystem;
        void OnFixedUpdate(ECS::World& world, float) override { world.Clear(); }
    };
    ClearsTheWorld clearer("Clearer", {.HasFixedUpdate = true});
    BufferNamedSystem after("PlayerMotor", {.HasFixedUpdate = true});
    ECS::World world;
    ns::StartUserSystems(world);
    ns::RunFrame(world);

    EXPECT_EQ(ChildrenOf(CloseFrame(), "UserSystems.OnFixedUpdate"), std::vector<std::string>{"Clearer"});
    ns::StopUserSystems(world);
}

// A module reload drops its systems and frees their names while the profiler still holds the frame they ran in.
TEST_F(UserSystemCpuProfile, ARowKeepsItsNameAfterTheSystemIsGone)
{
    BufferNamedSystem reloaded("ReloadedSystem");
    ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 1.0f / 60.0f);
    ns::ClearUserSystems();
    std::strncpy(reloaded.NameBuffer.data(), "Overwritten", reloaded.NameBuffer.size() - 1);

    const std::vector<CpuProfiler::TreeRow> tree = CloseFrame();
    EXPECT_EQ(ChildrenOf(tree, "UserSystems.OnUpdate"), std::vector<std::string>{"ReloadedSystem"});
}

// TickUserSystems runs every play frame. With the profiler off, its rows cost no heap request: the names
// are made at registration. (An armed profiler builds its frame tree on the heap, for every scope.)
TEST_F(UserSystemCpuProfile, AWarmFrameWithTheProfilerOffAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const ns::UserSystemType everyHook{.HasFixedUpdate = true, .HasPostSimulation = true};
    BufferNamedSystem player("PlayerInput", everyHook), camera("CameraRig", everyHook);
    ECS::World world;
    ns::StartUserSystems(world);
    CpuProfiler::Get().SetEnabled(false);
    ns::RunFrame(world);
    std::uint64_t heapRequests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ns::RunFrame(world);
        heapRequests = scope.Count();
    }
    EXPECT_EQ(heapRequests, 0u);
    ns::StopUserSystems(world);
}
