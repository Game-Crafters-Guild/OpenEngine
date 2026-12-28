#pragma once

// The time limit of the fault report of a Windows test process (TestProcessFaultReport_Win32.cpp).

#include <chrono>

namespace GameEngine::TestUtils
{

/// The report's time limit for `value`, the text of the test-only variable GE_TEST_FAULT_REPORT_TIME_LIMIT_MS (null
/// when it is not set). The variable can only shorten the limit: a whole number of milliseconds from 1 to the default
/// limit is taken, and any other text keeps the default.
std::chrono::milliseconds FaultReportTimeLimitFor(const wchar_t* value);

} // namespace GameEngine::TestUtils
