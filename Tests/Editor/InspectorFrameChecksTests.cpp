// The asset inspector's frame checks: each runs once a frame, a check that rebuilds the inspector outlives the
// rebuild and leaves the new tree's list whole, and a frame in which nothing changed asks the heap for nothing.

#include <gtest/gtest.h>

#include "Memory/AllocationCountScope.h"
#include "Panels/Inspector/InspectorFrameChecks.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

using GameEngine::Editor::InspectorFrameChecks;

namespace
{

TEST(InspectorFrameChecksTests, ChecksAddedDuringARunFollowTheOnesThatRan)
{
    InspectorFrameChecks checks;
    std::vector<int> ran;
    bool added = false;
    checks.List().push_back([&ran] { ran.push_back(1); });
    checks.List().push_back(
        [&ran, &checks, &added]
        {
            ran.push_back(2);
            if (!added)
            {
                added = true;
                checks.List().push_back([&ran] { ran.push_back(3); });
            }
        });

    checks.RunAll();
    EXPECT_EQ(ran, (std::vector<int>{1, 2})) << "a check added during a run waits for the next frame";
    EXPECT_EQ(checks.List().size(), 3u);

    ran.clear();
    checks.RunAll();
    EXPECT_EQ(ran, (std::vector<int>{1, 2, 3}));
}

// The rebuild clears the list and fills it with the new tree's checks while the check that asked for it runs.
TEST(InspectorFrameChecksTests, ACheckThatRebuildsTheInspectorLivesUntilItReturnsAndTheNewListIsWhole)
{
    struct Frame
    {
        InspectorFrameChecks Checks;
        std::weak_ptr<int> Token;
        bool TokenAliveAfterClear = false;
        int Later = 0;
        int Rebuilt = 0;
    };
    Frame frame;
    auto alive = std::make_shared<int>(7);
    frame.Token = alive;
    frame.Checks.List().push_back(
        [&frame, token = std::move(alive)]
        {
            if (!token)
                return;
            // Taken before the clear: in a list run in place the clear destroys this closure and its captures.
            Frame& f = frame;
            f.Checks.Clear();
            f.Checks.List().push_back([&f] { ++f.Rebuilt; });
            f.TokenAliveAfterClear = !f.Token.expired();
        });
    frame.Checks.List().push_back([&frame] { ++frame.Later; });

    frame.Checks.RunAll();
    EXPECT_TRUE(frame.TokenAliveAfterClear) << "the clear destroyed the running check";
    EXPECT_TRUE(frame.Token.expired()) << "the cleared tree's checks outlived the run";
    EXPECT_EQ(frame.Later, 0) << "a check of the cleared tree ran";
    EXPECT_EQ(frame.Rebuilt, 0) << "the new tree's check waits for the next frame";
    ASSERT_EQ(frame.Checks.List().size(), 1u);

    frame.Checks.RunAll();
    EXPECT_EQ(frame.Rebuilt, 1);
}

// The editor runs the checks every frame.
TEST(InspectorFrameChecksTests, AFrameInWhichNothingChangedAsksForNoMemory)
{
    InspectorFrameChecks checks;
    int runs = 0;
    checks.List().push_back([&runs] { ++runs; });
    // A closure over std::function's inline buffer on every standard library, as a check that
    // holds its refresh request can be.
    checks.List().push_back([&runs, pad = std::array<unsigned char, 128>{}] { runs += 1 + pad[0]; });
    checks.RunAll();

    std::uint64_t requests = 0;
    {
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        checks.RunAll();
        requests = scope.Count();
    }
    EXPECT_EQ(runs, 4);
    EXPECT_EQ(requests, 0u) << "a frame with two checks and no rebuild";
}

} // namespace
