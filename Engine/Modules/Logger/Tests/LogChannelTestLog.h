#pragma once

#include "Logger/LogChannel.h"

namespace LoggerTests
{
GE_LOG_CHANNEL(QuietTestLog, "Tests.Quiet", Warning)

/// The QuietTestLog accessor as LogChannelSecondUnit.cpp sees it.
const Logger::LogChannel& QuietTestLogInSecondUnit();

/// Logs one Info record on QuietTestLog from LogChannelSecondUnit.cpp. Info is below the channel's Warning
/// default, and GE_LOG keeps it in every configuration.
void LogInfoInSecondUnit(int value);
} // namespace LoggerTests
