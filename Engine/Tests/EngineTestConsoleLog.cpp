// Gives a test executable that loads Engine the engine's console log from its first test, at Info
// (the level a log capture gives back). Engine.dll logs through its own Logger state, which has no
// sink until it is initialized, so a filtered run would otherwise show no engine line.
#include "Core/EngineLoggerBridge.h"
#include "Logger/LogLevel.h"
#include "Logger/Logger.h"

#include <gtest/gtest.h>

namespace
{

class EngineTestConsoleLogEnvironment : public ::testing::Environment
{
  public:
    void SetUp() override
    {
        Logger::Log::RedirectToSharedState(GameEngine::GetEngineLoggerState());
        if (Logger::Log::GetLogLevel() == Logger::LogLevel::Off)
            Logger::Log::Initialize({Logger::LogLevel::Info, false});
    }
};

// GTest takes ownership and runs SetUp() before the first test.
[[maybe_unused]] const ::testing::Environment* const g_EngineTestConsoleLogEnvironment =
    ::testing::AddGlobalTestEnvironment(new EngineTestConsoleLogEnvironment());

} // namespace
