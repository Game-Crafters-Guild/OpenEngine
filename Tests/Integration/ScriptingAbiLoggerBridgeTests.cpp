#include <gtest/gtest.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "Logger/FileSink.h"
#include "Logger/Logger.h"
#include "Scripting/ScriptingABI.h"
#include "Scripting/ScriptingTestHooks.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"

using namespace std::filesystem;

// The logger bridge seam exists only where GE_DEBUG_INSTRUMENTATION is 1, so these tests do too.
// The helpers stay inside the guard: outside it they are unreferenced (C4505, an error where warnings are errors).
#if GE_DEBUG_INSTRUMENTATION

namespace
{

static std::string ReadAllText(const path& p)
{
    std::ifstream ifs(p, std::ios::in | std::ios::binary);
    std::stringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

} // namespace

// Each test logs into its own temporary folder. TearDown detaches every sink before the folder is removed,
// so no later test in the process inherits a sink or an open log file.
class ScriptingAbiLoggerBridge : public ::testing::Test
{
  protected:
    void TearDown() override { GameEngine::ResetNativeLoggerBridgeForTests(); }

    GameEngine::TestUtils::ScopedTempDir m_Folder{GameEngine::TestUtils::MakeUniqueTempDirectory("GE_LoggerBridgeTests")};
};

TEST_F(ScriptingAbiLoggerBridge, AttachesFileSinkWhenNoSinksAndGeLogFileSet)
{
    using Logger::Log;

    // Reset bridge and logger state so we can exercise the lazy GE_LOGFILE wiring.
    GameEngine::ResetNativeLoggerBridgeForTests();

    // Ensure no sinks are present before the first GE_Log call.
    EXPECT_EQ(Log::GetSinkCount(), static_cast<size_t>(0));

    const path logPath = m_Folder.Path() / "bridge_no_sinks.log";
    const GameEngine::Testing::ScopedEnvVar logFile("GE_LOGFILE", logPath.string());

    const char* msg = "[BridgeTest] Hello from GE_Log";
    ASSERT_EQ(GE_Log(GE_Log_Info, msg, static_cast<uint32_t>(strlen(msg))), GE_Result_Ok);
    Log::Flush();

    ASSERT_TRUE(exists(logPath));
    auto text = ReadAllText(logPath);
    EXPECT_NE(text.find("[BridgeTest] Hello from GE_Log"), std::string::npos);
}

// The Editor names its log file in GE_LOGFILE. A folder with letters that no single code page holds (Greek and Hebrew
// here) reaches the native logger's file sink as written.
TEST_F(ScriptingAbiLoggerBridge, AttachesFileSinkAtAGeLogFilePathWithLettersOutsideTheCodePage)
{
    using Logger::Log;

    GameEngine::ResetNativeLoggerBridgeForTests();
    EXPECT_EQ(Log::GetSinkCount(), static_cast<size_t>(0));

    const path logPath = m_Folder.Path() / GameEngine::PathFromUtf8("\xCE\xA9\xD7\x90") / "bridge.log";
    const GameEngine::Testing::ScopedEnvVar logFile("GE_LOGFILE", GameEngine::PathToUtf8(logPath));

    const char* msg = "[BridgeTest] Hello from GE_Log in a folder outside the code page";
    ASSERT_EQ(GE_Log(GE_Log_Info, msg, static_cast<uint32_t>(strlen(msg))), GE_Result_Ok);
    Log::Flush();

    ASSERT_TRUE(exists(logPath)) << "the native logger did not open the file that GE_LOGFILE names";
    EXPECT_NE(ReadAllText(logPath).find("outside the code page"), std::string::npos);
}

TEST_F(ScriptingAbiLoggerBridge, RespectsPreconfiguredSinksAndIgnoresGeLogFile)
{
    using Logger::Log;

    GameEngine::ResetNativeLoggerBridgeForTests();

    // Manually configure a file sink before the first GE_Log call.
    const path preconfiguredPath = m_Folder.Path() / "bridge_preconfigured.log";
    const path ignoredPath = m_Folder.Path() / "bridge_ignored.log";

    Logger::Log::Config cfg;
    cfg.GlobalMinLevel = Logger::LogLevel::Debug;
    Log::Initialize(cfg);

    Logger::FileSink::Config fileCfg;
    fileCfg.path = preconfiguredPath;
    fileCfg.append = false;
    fileCfg.minLevel = Logger::LogLevel::Debug;
    fileCfg.includeTimestamp = false;
    Log::AddSink(std::make_unique<Logger::FileSink>(fileCfg));

    EXPECT_GT(Log::GetSinkCount(), static_cast<size_t>(0));

    // Set GE_LOGFILE to a different path; the bridge should detect existing
    // sinks and *not* attach a new FileSink using this value.
    const GameEngine::Testing::ScopedEnvVar logFile("GE_LOGFILE", ignoredPath.string());

    const char* msg = "[BridgeTest] Preconfigured sink only";
    ASSERT_EQ(GE_Log(GE_Log_Info, msg, static_cast<uint32_t>(strlen(msg))), GE_Result_Ok);
    Log::Flush();

    ASSERT_TRUE(exists(preconfiguredPath));
    auto preText = ReadAllText(preconfiguredPath);
    EXPECT_NE(preText.find("Preconfigured sink only"), std::string::npos);

    // The ignored GE_LOGFILE path should not have been created or should be empty.
    if (exists(ignoredPath))
    {
        auto ignoredText = ReadAllText(ignoredPath);
        EXPECT_TRUE(ignoredText.empty());
    }
}

#endif
