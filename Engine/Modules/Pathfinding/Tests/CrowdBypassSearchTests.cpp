// The order of the walkers that ask for a try at another route in one step (CrowdManager, RouteRoundHeldWays). Their
// searches share the nodes of the step, so only the first of them may get its try.

#include "CrowdBypassSearch.h"

#include <gtest/gtest.h>

#include <vector>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

// Each search fills the nodes of its step, so one walker tries in a step. More walkers stand than a retry period has
// steps, so one of them can always try again; the walker that stalls last still tries after one try of each.
TEST(CrowdBypassSearch, AWalkerBehindMoreWalkersThanARetryPeriodHasStepsGetsItsTry)
{
    constexpr float32 kStepSeconds = 0.1f;
    constexpr float32 kRetrySeconds = 3.0f;
    constexpr int32 kStanding = 60;
    constexpr int32 kSteps = 300;
    std::vector<BypassTry> walkers;
    for (int32 agent = 0; agent < kStanding; ++agent)
        walkers.push_back({.Agent = agent, .StalledSeconds = 100.0f});
    walkers.push_back({.Agent = kStanding});

    int32 step = 0;
    while (walkers.back().TriedAtStall == 0.0f && step < kSteps)
    {
        ++step;
        BypassTry* next = nullptr;
        for (BypassTry& walker : walkers)
        {
            walker.StalledSeconds += kStepSeconds;
            if (walker.StalledSeconds >= walker.TriedAtStall + kRetrySeconds && (!next || SearchesFirst(walker, *next)))
                next = &walker;
        }
        if (next)
            next->TriedAtStall = next->StalledSeconds;
    }
    EXPECT_LE(step, kStanding + 1) << "the walker that stalled last did not get its turn";
}

TEST(CrowdBypassSearch, OfTwoWalkersThatWaitAsLongTheLowerSlotSearchesFirst)
{
    const BypassTry low{.Agent = 2, .StalledSeconds = 3.0f};
    const BypassTry high{.Agent = 5, .StalledSeconds = 9.0f, .TriedAtStall = 6.0f};
    EXPECT_TRUE(SearchesFirst(low, high));
    EXPECT_FALSE(SearchesFirst(high, low));
    EXPECT_FALSE(SearchesFirst(low, low));
}
