#include "Engine/Rendering/DDGISolveBudget.h"

#include <gtest/gtest.h>

namespace GameEngine::Engine::Renderer
{
namespace
{

constexpr float kFastFrameMs = 8.0f;   // well under the 17.2 grow threshold
constexpr float kMissFrameMs = 20.0f;  // over the 18.5 shrink threshold
constexpr float kStallFrameMs = 200.0f;  // overload band: [100, 1000)
constexpr float kPauseFrameMs = 5000.0f; // pause band: >= 1000

TEST(DDGISolveBudget, StartsAtCeilingAndHoldsUnderFastCadence)
{
    DDGISolveBudget budget;
    const uint32 ceiling = budget.RaysPerTick();
    for (int i = 0; i < 300; ++i)
        budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), ceiling);
}

TEST(DDGISolveBudget, CadenceMissHalvesTowardFloorWithCooldown)
{
    DDGISolveBudget budget;
    const uint32 ceiling = budget.RaysPerTick();

    // The EMA needs a few miss frames to cross the threshold, then shrinks.
    for (int i = 0; i < 20 && budget.RaysPerTick() == ceiling; ++i)
        budget.Tick(kMissFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), ceiling / 2);

    // Cooldown: fast frames immediately after a shrink must NOT grow it back
    // (a render-bound scene would otherwise saw-tooth floor <-> ceiling).
    const uint32 afterShrink = budget.RaysPerTick();
    for (int i = 0; i < 60; ++i)
        budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), afterShrink);

    // After the cooldown expires, sustained headroom grows it again.
    for (int i = 0; i < 120; ++i)
        budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    EXPECT_GT(budget.RaysPerTick(), afterShrink);
}

TEST(DDGISolveBudget, SustainedMissesConvergeOnFloorNeverBelow)
{
    DDGISolveBudget budget;
    for (int i = 0; i < 1000; ++i)
        budget.Tick(kMissFrameMs, Platform::ThermalState::Unknown);
    const uint32 floor = budget.RaysPerTick();
    EXPECT_EQ(floor, 2048u);
    budget.Tick(kMissFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), floor);
}

TEST(DDGISolveBudget, OneStallIsIgnoredTwoShrink)
{
    DDGISolveBudget budget;
    const uint32 ceiling = budget.RaysPerTick();

    // A single overload frame between healthy ones: no shrink.
    budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    budget.Tick(kStallFrameMs, Platform::ThermalState::Unknown);
    budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), ceiling);

    // Two consecutive overload frames: back off.
    budget.Tick(kStallFrameMs, Platform::ThermalState::Unknown);
    budget.Tick(kStallFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), ceiling / 2);
}

TEST(DDGISolveBudget, PauseIsDiscardedNotPressure)
{
    DDGISolveBudget budget;
    const uint32 ceiling = budget.RaysPerTick();
    // A debugger break / host stall, however long and however repeated,
    // never shrinks the budget and never arms the overload streak.
    for (int i = 0; i < 10; ++i)
        budget.Tick(kPauseFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), ceiling);
    // A pause between two stalls also breaks the streak.
    budget.Tick(kStallFrameMs, Platform::ThermalState::Unknown);
    budget.Tick(kPauseFrameMs, Platform::ThermalState::Unknown);
    budget.Tick(kStallFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), ceiling);
}

TEST(DDGISolveBudget, RestResumeClampsStaleHighBudget)
{
    DDGISolveBudget budget;
    EXPECT_GT(budget.RaysPerTick(), 4096u);
    budget.OnRestResume();
    EXPECT_EQ(budget.RaysPerTick(), 4096u);

    // The clamp is a ceiling, not a floor: a budget already below the resume
    // reserve is left alone.
    for (int i = 0; i < 1000; ++i)
        budget.Tick(kMissFrameMs, Platform::ThermalState::Unknown);
    const uint32 low = budget.RaysPerTick();
    ASSERT_LT(low, 4096u);
    budget.OnRestResume();
    EXPECT_EQ(budget.RaysPerTick(), low);
}

TEST(DDGISolveBudget, GrowsBackAfterRestResumeWhenCadenceAllows)
{
    DDGISolveBudget budget;
    budget.OnRestResume();
    const uint32 clamped = budget.RaysPerTick();
    // Its short cooldown holds first (the cooldown decrements before the
    // grow check, so growth starts on the tick the counter reaches zero),
    // then headroom grows the budget again.
    for (int i = 0; i < 29; ++i)
        budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), clamped);
    for (int i = 0; i < 200; ++i)
        budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    EXPECT_GT(budget.RaysPerTick(), clamped);
}

TEST(DDGISolveBudget, ConvergedThrottleCapsWithoutDisturbingTheController)
{
    DDGISolveBudget budget;
    const uint32 ceiling = budget.RaysPerTick();
    budget.SetConvergedThrottle(true);
    EXPECT_TRUE(budget.IsConvergedThrottled());
    EXPECT_EQ(budget.RaysPerTick(), 2048u);
    // The controller keeps measuring underneath the cap: releasing the
    // throttle returns the budget it had, not a reset one.
    for (int i = 0; i < 50; ++i)
        budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    budget.SetConvergedThrottle(false);
    EXPECT_EQ(budget.RaysPerTick(), ceiling);

    // A cap, not a floor: the cadence controller's own floor is the same
    // 2048, so a budget driven all the way down reads 2048 with the throttle
    // off and stays exactly there with it on.
    for (int i = 0; i < 1000; ++i)
        budget.Tick(kMissFrameMs, Platform::ThermalState::Unknown);
    const uint32 low = budget.RaysPerTick();
    ASSERT_LE(low, 2048u);
    budget.SetConvergedThrottle(true);
    EXPECT_EQ(budget.RaysPerTick(), low);
}

TEST(DDGISolveBudget, ThermalUnknownAndNominalLeaveCeilingUnchanged)
{
    DDGISolveBudget budget;
    const uint32 ceiling = budget.RaysPerTick();
    EXPECT_EQ(ceiling, 98304u);
    EXPECT_TRUE(budget.ThrottleWouldReduce());

    for (int i = 0; i < 100; ++i)
        budget.Tick(kFastFrameMs, Platform::ThermalState::Unknown);
    EXPECT_EQ(budget.RaysPerTick(), ceiling);

    for (int i = 0; i < 100; ++i)
        budget.Tick(kFastFrameMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), ceiling);
}

TEST(DDGISolveBudget, ThermalPressureStepsDownImmediatelyWithoutDisturbingCadence)
{
    DDGISolveBudget budget;
    budget.Tick(kFastFrameMs, Platform::ThermalState::Fair);
    EXPECT_EQ(budget.RaysPerTick(), 49152u);

    budget.Tick(kFastFrameMs, Platform::ThermalState::Serious);
    EXPECT_EQ(budget.RaysPerTick(), 24576u);

    budget.Tick(kFastFrameMs, Platform::ThermalState::Critical);
    EXPECT_EQ(budget.RaysPerTick(), 2048u);

    // Direct jump from Nominal to Critical caps on the first tick.
    DDGISolveBudget directBudget;
    directBudget.Tick(kFastFrameMs, Platform::ThermalState::Critical);
    EXPECT_EQ(directBudget.RaysPerTick(), 2048u);

    // Overload and pause frames also enforce immediate thermal step-down.
    DDGISolveBudget overloadBudget;
    overloadBudget.Tick(kStallFrameMs, Platform::ThermalState::Serious);
    EXPECT_EQ(overloadBudget.RaysPerTick(), 24576u);

    DDGISolveBudget pauseBudget;
    pauseBudget.Tick(kPauseFrameMs, Platform::ThermalState::Critical);
    EXPECT_EQ(pauseBudget.RaysPerTick(), 2048u);
}

TEST(DDGISolveBudget, ThrottleWouldReduceReflectsThermalCeiling)
{
    DDGISolveBudget budget;
    EXPECT_TRUE(budget.ThrottleWouldReduce());

    budget.Tick(kFastFrameMs, Platform::ThermalState::Fair);
    EXPECT_TRUE(budget.ThrottleWouldReduce());

    budget.Tick(kFastFrameMs, Platform::ThermalState::Serious);
    EXPECT_TRUE(budget.ThrottleWouldReduce());

    // Critical already caps at the 2048 patrol floor, so converged readback is skipped.
    budget.Tick(kFastFrameMs, Platform::ThermalState::Critical);
    EXPECT_FALSE(budget.ThrottleWouldReduce());
}

TEST(DDGISolveBudget, ThermalRecoveryStepsUpOneTierPerHoldWindow)
{
    constexpr float kStepMs = 10.0f;
    constexpr int kTicksPerHold = 3000;

    DDGISolveBudget budget;
    budget.Tick(kStepMs, Platform::ThermalState::Critical);
    ASSERT_EQ(budget.RaysPerTick(), 2048u);

    // Critical -> Serious requires a full 30 s of cooler readings.
    for (int i = 0; i < kTicksPerHold - 1; ++i)
        budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 2048u);

    budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 24576u);
    EXPECT_TRUE(budget.ThrottleWouldReduce());

    // Serious -> Fair requires another 30 s hold.
    for (int i = 0; i < kTicksPerHold - 1; ++i)
        budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 24576u);

    budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 49152u);

    // Fair -> Nominal restores the undisturbed cadence ceiling (98304).
    for (int i = 0; i < kTicksPerHold - 1; ++i)
        budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 49152u);

    budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 98304u);

    // Single-tier partial recovery stops at Serious without reaching Fair.
    DDGISolveBudget seriousRecovery;
    seriousRecovery.Tick(kStepMs, Platform::ThermalState::Critical);
    for (int i = 0; i < kTicksPerHold * 2 + 500; ++i)
        seriousRecovery.Tick(kStepMs, Platform::ThermalState::Serious);
    EXPECT_EQ(seriousRecovery.RaysPerTick(), 24576u);

    // Two-tier partial recovery steps Critical -> Serious -> Fair and stops at Fair.
    DDGISolveBudget fairRecovery;
    fairRecovery.Tick(kStepMs, Platform::ThermalState::Critical);
    for (int i = 0; i < kTicksPerHold; ++i)
        fairRecovery.Tick(kStepMs, Platform::ThermalState::Fair);
    EXPECT_EQ(fairRecovery.RaysPerTick(), 24576u);
    for (int i = 0; i < kTicksPerHold; ++i)
        fairRecovery.Tick(kStepMs, Platform::ThermalState::Fair);
    EXPECT_EQ(fairRecovery.RaysPerTick(), 49152u);
    for (int i = 0; i < kTicksPerHold + 500; ++i)
        fairRecovery.Tick(kStepMs, Platform::ThermalState::Fair);
    EXPECT_EQ(fairRecovery.RaysPerTick(), 49152u);

    // Overshoot past 30 s on a step-up resets the hold accumulator to zero.
    DDGISolveBudget overshootBudget;
    overshootBudget.Tick(kStepMs, Platform::ThermalState::Critical);
    for (int i = 0; i < kTicksPerHold - 1; ++i)
        overshootBudget.Tick(kStepMs, Platform::ThermalState::Nominal);
    ASSERT_EQ(overshootBudget.RaysPerTick(), 2048u);
    overshootBudget.Tick(500.0f, Platform::ThermalState::Nominal);
    EXPECT_EQ(overshootBudget.RaysPerTick(), 24576u);
    for (int i = 0; i < kTicksPerHold - 1; ++i)
        overshootBudget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(overshootBudget.RaysPerTick(), 24576u);
    overshootBudget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(overshootBudget.RaysPerTick(), 49152u);
}

TEST(DDGISolveBudget, ThermalRecoveryIgnoresPauseAndNonPositiveTicksAndResetsOnSpike)
{
    constexpr float kStepMs = 10.0f;

    DDGISolveBudget budget;
    budget.Tick(kStepMs, Platform::ThermalState::Critical);

    // Pause, zero, and negative frame deltas must not advance recovery.
    for (int i = 0; i < 2500; ++i)
        budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    for (int i = 0; i < 10; ++i)
        budget.Tick(kPauseFrameMs, Platform::ThermalState::Nominal);
    for (int i = 0; i < 100; ++i)
    {
        budget.Tick(0.0f, Platform::ThermalState::Nominal);
        budget.Tick(-50.0f, Platform::ThermalState::Nominal);
    }
    EXPECT_EQ(budget.RaysPerTick(), 2048u);

    // The remaining 5 s of positive non-pause ticks complete the 30 s hold.
    for (int i = 0; i < 499; ++i)
        budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 2048u);
    budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 24576u);

    // Returning to the active tier mid-recovery resets the hold accumulator.
    for (int i = 0; i < 2500; ++i)
        budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    budget.Tick(kStepMs, Platform::ThermalState::Serious);
    for (int i = 0; i < 2500; ++i)
        budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 24576u);

    // A hotter spike steps down immediately and clears recovery progress.
    budget.Tick(kStepMs, Platform::ThermalState::Critical);
    EXPECT_EQ(budget.RaysPerTick(), 2048u);

    for (int i = 0; i < 2999; ++i)
        budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 2048u);
    budget.Tick(kStepMs, Platform::ThermalState::Nominal);
    EXPECT_EQ(budget.RaysPerTick(), 24576u);
}

TEST(DDGISolveBudget, ThermalCeilingTakesMinimumWithConvergedThrottleAndRestResume)
{
    DDGISolveBudget budget;
    budget.Tick(kFastFrameMs, Platform::ThermalState::Fair);
    ASSERT_EQ(budget.RaysPerTick(), 49152u);

    budget.SetConvergedThrottle(true);
    EXPECT_EQ(budget.RaysPerTick(), 2048u);
    budget.SetConvergedThrottle(false);
    EXPECT_EQ(budget.RaysPerTick(), 49152u);

    // Rest-resume clamp (4096) wins over Fair (49152); Critical (2048) wins over 4096.
    budget.OnRestResume();
    EXPECT_EQ(budget.RaysPerTick(), 4096u);
    budget.Tick(kFastFrameMs, Platform::ThermalState::Critical);
    EXPECT_EQ(budget.RaysPerTick(), 2048u);
    EXPECT_FALSE(budget.ThrottleWouldReduce());

    // A cadence-driven floor (2048) is never raised by a higher thermal ceiling.
    DDGISolveBudget cadenceLow;
    for (int i = 0; i < 1000; ++i)
        cadenceLow.Tick(kMissFrameMs, Platform::ThermalState::Nominal);
    ASSERT_EQ(cadenceLow.RaysPerTick(), 2048u);
    cadenceLow.Tick(kMissFrameMs, Platform::ThermalState::Fair);
    EXPECT_EQ(cadenceLow.RaysPerTick(), 2048u);
}

}  // namespace
}  // namespace GameEngine::Engine::Renderer
