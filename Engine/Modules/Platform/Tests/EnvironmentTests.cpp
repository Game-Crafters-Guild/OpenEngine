#include <gtest/gtest.h>

#include "Platform/Environment.h"
#include "TestEnvVar.h"
#include "Types/PathUtils.h"

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

using GameEngine::Platform::EnvironmentPath;
using GameEngine::Platform::EnvironmentSwitchEnabled;

namespace
{

constexpr const char* kSwitch = "GE_PLATFORM_ENVIRONMENT_TEST_SWITCH";
constexpr const char* kPathVariable = "GE_PLATFORM_ENVIRONMENT_TEST_PATH";

void SetSwitch(const char* value)
{
#if defined(_WIN32)
    _putenv_s(kSwitch, value);
#else
    setenv(kSwitch, value, 1);
#endif
}

void ClearSwitch()
{
#if defined(_WIN32)
    _putenv_s(kSwitch, "");
#else
    unsetenv(kSwitch);
#endif
}

struct ScopedSwitchClear
{
    ~ScopedSwitchClear() { ClearSwitch(); }
};

} // namespace

TEST(EnvironmentSwitch, UnsetAndEmptyReturnTheDefault)
{
    ScopedSwitchClear clear;
    ClearSwitch();
    EXPECT_FALSE(EnvironmentSwitchEnabled(kSwitch, false));
    EXPECT_TRUE(EnvironmentSwitchEnabled(kSwitch, true));

    SetSwitch("");
    EXPECT_FALSE(EnvironmentSwitchEnabled(kSwitch, false));
    EXPECT_TRUE(EnvironmentSwitchEnabled(kSwitch, true));
}

TEST(EnvironmentSwitch, OffSpellingsAreOffInAnyCase)
{
    ScopedSwitchClear clear;
    for (const char* off : {"0", "false", "FALSE", "False", "off", "OFF", "no", "No"})
    {
        SetSwitch(off);
        EXPECT_FALSE(EnvironmentSwitchEnabled(kSwitch, false)) << off;
        EXPECT_FALSE(EnvironmentSwitchEnabled(kSwitch, true)) << off << " must win over a true default";
    }
}

// A value with letters that no single code page holds (Greek and Hebrew here) comes back as the path it spells.
TEST(EnvironmentPath, AValueWithLettersOutsideTheCodePageKeepsThem)
{
    const std::string value = "C:/\xCE\xA9\xD7\x90/game.log";
    const GameEngine::Testing::ScopedEnvVar variable(kPathVariable, value);

    const std::optional<std::filesystem::path> path = EnvironmentPath(kPathVariable);

    ASSERT_TRUE(path.has_value());
    EXPECT_EQ(GameEngine::PathToUtf8(*path), value);
}

TEST(EnvironmentPath, AnUnsetVariableIsNoPath)
{
    const GameEngine::Testing::ScopedEnvVar variable(kPathVariable, "");

    EXPECT_FALSE(EnvironmentPath(kPathVariable).has_value());
}

TEST(EnvironmentSwitch, AnyOtherValueIsOn)
{
    ScopedSwitchClear clear;
    for (const char* on : {"1", "true", "on", "yes", "2", "00", "nope"})
    {
        SetSwitch(on);
        EXPECT_TRUE(EnvironmentSwitchEnabled(kSwitch, false)) << on;
    }
}
