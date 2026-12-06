// Every test executable on Apple compiles Tests/DeathTestChildCrashReports.cpp. These tests check that a death-test
// child of each style has no crash exception port, so macOS writes no crash report when the child dies, and that the
// test process itself keeps one, so a real crash of a test still writes a report.
#include <gtest/gtest.h>

#if defined(__APPLE__) && GTEST_HAS_DEATH_TEST
#include <mach/mach.h>

#include <cstdlib>

namespace
{
// Counts the crash and corpse exception ports set on this task; -1 when they cannot be read.
int CountCrashReportPorts()
{
    exception_mask_t masks[EXC_TYPES_COUNT];
    mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t behaviors[EXC_TYPES_COUNT];
    thread_state_flavor_t flavors[EXC_TYPES_COUNT];
    mach_msg_type_number_t count = EXC_TYPES_COUNT;
    const kern_return_t result = task_get_exception_ports(mach_task_self(), EXC_MASK_CRASH | EXC_MASK_CORPSE_NOTIFY,
                                                          masks, &count, ports, behaviors, flavors);
    if (result != KERN_SUCCESS)
        return -1;
    int validPorts = 0;
    for (mach_msg_type_number_t i = 0; i < count; ++i)
    {
        if (MACH_PORT_VALID(ports[i]))
        {
            ++validPorts;
            mach_port_deallocate(mach_task_self(), ports[i]);
        }
    }
    return validPorts;
}

// Exits with 0 when no crash or corpse exception port of the task is set, 1 when one is, 2 when they cannot be read.
void ExitWithCrashPortState()
{
    const int validPorts = CountCrashReportPorts();
    std::_Exit(validPorts < 0 ? 2 : (validPorts > 0 ? 1 : 0));
}

TEST(DeathTestChild, HasNoCrashReportPort)
{
    EXPECT_EXIT(ExitWithCrashPortState(), ::testing::ExitedWithCode(0), "");
}

TEST(DeathTestChild, ThreadsafeChildHasNoCrashReportPort)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(ExitWithCrashPortState(), ::testing::ExitedWithCode(0), "");
}

// A process that a launcher started without a crash port fails here too; a real crash of it writes no report either.
TEST(DeathTestChild, TestProcessKeepsItsCrashReportPort)
{
    EXPECT_GT(CountCrashReportPorts(), 0) << "the test process has no crash or corpse exception port";
}
} // namespace
#endif
