#include "Platform/ThermalState.h"

#if defined(__APPLE__)
#include "ThermalState/ThermalState_mac.h"
#endif

#include <cstdint>
#if defined(__APPLE__)
#include <limits>
#include <thread>
#endif

#include <gtest/gtest.h>

namespace
{

using GameEngine::Platform::GetThermalState;
using GameEngine::Platform::ThermalState;

#if defined(__APPLE__)
bool IsKnownThermalState(ThermalState state)
{
    return state == ThermalState::Nominal || state == ThermalState::Fair ||
           state == ThermalState::Serious || state == ThermalState::Critical;
}
#endif

} // namespace

TEST(ThermalStateTests, ThermalStateValuesAreOrderedFromUnknownToCritical)
{
    EXPECT_EQ(static_cast<std::uint8_t>(ThermalState::Unknown), std::uint8_t{0});
    EXPECT_LT(ThermalState::Unknown, ThermalState::Nominal);
    EXPECT_LT(ThermalState::Nominal, ThermalState::Fair);
    EXPECT_LT(ThermalState::Fair, ThermalState::Serious);
    EXPECT_LT(ThermalState::Serious, ThermalState::Critical);
}

#if defined(__APPLE__)

TEST(ThermalStateTests, AppleThermalStateMappingCoversAllLevelsAndRejectsOutOfRange)
{
    using GameEngine::Platform::Detail::MapAppleThermalState;

    // NSProcessInfoThermalState values: Nominal=0, Fair=1, Serious=2, Critical=3.
    EXPECT_EQ(MapAppleThermalState(0), ThermalState::Nominal);
    EXPECT_EQ(MapAppleThermalState(1), ThermalState::Fair);
    EXPECT_EQ(MapAppleThermalState(2), ThermalState::Serious);
    EXPECT_EQ(MapAppleThermalState(3), ThermalState::Critical);

    EXPECT_EQ(MapAppleThermalState(-1), ThermalState::Unknown);
    EXPECT_EQ(MapAppleThermalState(4), ThermalState::Unknown);
    EXPECT_EQ(MapAppleThermalState(99), ThermalState::Unknown);
    EXPECT_EQ(MapAppleThermalState(-100), ThermalState::Unknown);
    EXPECT_EQ(MapAppleThermalState(256), ThermalState::Unknown);
    EXPECT_EQ(MapAppleThermalState(std::numeric_limits<long>::min()), ThermalState::Unknown);
    EXPECT_EQ(MapAppleThermalState(std::numeric_limits<long>::max()), ThermalState::Unknown);
}

TEST(ThermalStateTests, LiveThermalStateReportsAValidMacOSLevel)
{
    const ThermalState state = GetThermalState();
    EXPECT_TRUE(IsKnownThermalState(state));
}

TEST(ThermalStateTests, LiveThermalStateReportsAValidMacOSLevelOnWorkerThread)
{
    // Proves a non-main-thread call returns a known state; thread safety relies
    // on Apple's NSProcessInfo contract.
    ThermalState workerState = ThermalState::Unknown;
    std::thread worker([&workerState] { workerState = GetThermalState(); });
    worker.join();

    EXPECT_TRUE(IsKnownThermalState(workerState));
}

#else

TEST(ThermalStateTests, NonApplePlatformsReportUnknownThermalState)
{
    EXPECT_EQ(GetThermalState(), ThermalState::Unknown);
}

#endif
