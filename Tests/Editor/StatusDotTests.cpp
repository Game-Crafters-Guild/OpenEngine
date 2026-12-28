// The status dot: it carries its base class and exactly one state class, and a state change
// leaves no class of the state before it.

#include <gtest/gtest.h>

#include "UI/Controls/StatusDot.h"

#include <array>

using GameEngine::EditorUI::StatusDot;

TEST(StatusDot, ShowsOneClassPerState)
{
    constexpr std::array<const char*, 5> kClasses = {"status-dot-idle", "status-dot-running", "status-dot-ready",
                                                     "status-dot-warning", "status-dot-failed"};
    StatusDot dot;
    EXPECT_TRUE(dot.HasClass("status-dot"));
    EXPECT_TRUE(dot.HasClass("status-dot-idle")) << "a new dot reads Idle";

    const std::array<StatusDot::State, 6> sequence = {StatusDot::State::Running, StatusDot::State::Ready,
                                                       StatusDot::State::Warning, StatusDot::State::Failed,
                                                       StatusDot::State::Idle,    StatusDot::State::Ready};
    for (const StatusDot::State state : sequence)
    {
        dot.SetState(state);
        for (size_t index = 0; index < kClasses.size(); ++index)
            EXPECT_EQ(dot.HasClass(kClasses[index]), index == static_cast<size_t>(state))
                << kClasses[index] << " after the state " << static_cast<int>(state);
        EXPECT_TRUE(dot.HasClass("status-dot"));
    }
}
