// get_render_stats' ecsSystems rows: one row for each system that updated, with whether the frame's system pass runs
// it now, so a Play-only system that waits in edit mode shows as waiting.

#include <gtest/gtest.h>

#include "DebugServer/EcsSystemTimesReport.h"
#include "ECS/Systems.h"
#include "ECS/World.h"

#include <string>

using namespace GameEngine;

namespace
{
constexpr float32 kFrameSeconds = 1.0f / 60.0f;

class IdleSystem : public ECS::ISystem
{
public:
    explicit IdleSystem(const char* name) : m_Name(name) {}
    void Update(ECS::World&, float32) override {}
    const char* GetName() const override { return m_Name.c_str(); }

private:
    std::string m_Name;
};

class PlayOnlyIdleSystem : public IdleSystem
{
public:
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;
    using IdleSystem::IdleSystem;
};

// The row of the system named `name`, or null when the report has none.
const nlohmann::json* RowOf(const nlohmann::json& rows, const std::string& name)
{
    for (const nlohmann::json& row : rows)
    {
        if (row.value("name", std::string{}) == name)
            return &row;
    }
    return nullptr;
}
} // namespace

TEST(EcsSystemTimesReport, ARowSaysWhetherThePassRunsTheSystemNow)
{
    ECS::World world;
    ECS::SystemManager manager;
    manager.AddSystem<IdleSystem>("Always");
    manager.AddSystem<PlayOnlyIdleSystem>("PlayOnly");
    manager.SetPerformanceTracking(true);
    manager.Update(world, kFrameSeconds);

    manager.SetRunPlayOnlySystems(false);
    const nlohmann::json rows = Editor::BuildEcsSystemTimesReport(manager);

    const nlohmann::json* always = RowOf(rows, "Always");
    const nlohmann::json* playOnly = RowOf(rows, "PlayOnly");
    ASSERT_NE(always, nullptr);
    ASSERT_NE(playOnly, nullptr);
    EXPECT_EQ(always->value("runsNow", false), true) << "a system that declares nothing runs in edit mode";
    EXPECT_EQ(playOnly->value("runsNow", true), false) << "a Play-only system waits while Play-only systems do not run";
}
