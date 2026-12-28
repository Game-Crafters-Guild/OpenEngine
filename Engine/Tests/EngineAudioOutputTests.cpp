// An engine started with the default ApplicationConfig mixes on the Silent output
// and opens no audio device. GE_AUDIO_OUTPUT=silent also forces the Silent output
// when ApplicationConfig requests AudioOutput::Device.

#include "EngineLogCapture.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"

#include "Audio/AudioTypes.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Scripting/ScriptsConfig.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine
{
namespace
{

constexpr std::string_view kSilentOutputNotice = "Audio: output Silent";
constexpr std::string_view kNullBackendNotice = "Miniaudio backend initialized (backend=Null";

// Runs EngineCore::Initialize with the chosen audio output and GE_AUDIO_OUTPUT value,
// capturing Info-level engine log lines into m_Lines.
class EngineAudioOutputTests : public ::testing::Test
{
  protected:
    void StartEngine(Audio::AudioOutput audioOutput, std::string_view audioOutputEnvironment)
    {
        m_AudioOutputEnv.emplace("GE_AUDIO_OUTPUT", audioOutputEnvironment);
        m_Capture.emplace(&m_Lines, Logger::LogLevel::Info);

        // Positive control on the instrument: a zero read out of a sink that
        // receives nothing would pass a missing notice.
        Logger::Log::Info("EngineAudioOutput log-capture self test");
        Logger::Log::Flush();
        ASSERT_EQ(TestLog::CountLinesContaining(m_Lines, "log-capture self test"), 1u)
            << "the log capture is not receiving Info-level engine lines";
        m_Capture->Clear();

        m_OriginalWorkingDirectory = std::filesystem::current_path();
        m_Workspace = TestUtils::MakeUniqueTempDirectory("EngineAudioOutputTests");

        ApplicationConfig config{};
        config.AudioOutput = audioOutput;
        config.WorkspaceDirectory = m_Workspace.string();
        config.AssetDirectory = "Assets";
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        scriptsConfig.enableHotReload = false;
        scriptsConfig.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        m_EngineInitialized = true;
    }

    void TearDown() override
    {
        if (m_EngineInitialized)
        {
            EngineCore::GetInstance().Shutdown();
            m_EngineInitialized = false;
        }
        m_Capture.reset();
        m_AudioOutputEnv.reset();
        std::error_code ec;
        if (!m_OriginalWorkingDirectory.empty())
            std::filesystem::current_path(m_OriginalWorkingDirectory, ec);
        if (!m_Workspace.empty())
            std::filesystem::remove_all(m_Workspace, ec);
    }

    // Declared before the capture so the sink is torn down first.
    std::vector<std::string> m_Lines;
    std::optional<Testing::ScopedEnvVar> m_AudioOutputEnv;
    std::optional<TestLog::ScopedEngineLogCapture> m_Capture;
    std::filesystem::path m_OriginalWorkingDirectory;
    std::filesystem::path m_Workspace;
    bool m_EngineInitialized = false;
};

TEST_F(EngineAudioOutputTests, TheDefaultConfigMixesOnTheSilentOutput)
{
    StartEngine(ApplicationConfig{}.AudioOutput, "");
    // GetAudioSystem joins the asynchronous audio init.
    ASSERT_NE(EngineCore::GetInstance().GetAudioSystem(), nullptr);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, kSilentOutputNotice), 1u)
        << "the default ApplicationConfig opened an audio device";
}

TEST_F(EngineAudioOutputTests, DeviceConfigHonorsSilentEnvironmentOverride)
{
    StartEngine(Audio::AudioOutput::Device, "silent");
    ASSERT_NE(EngineCore::GetInstance().GetAudioSystem(), nullptr);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, kSilentOutputNotice), 1u)
        << "GE_AUDIO_OUTPUT=silent did not override ApplicationConfig::AudioOutput::Device";
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, kNullBackendNotice), 1u)
        << "GE_AUDIO_OUTPUT=silent did not initialize the null backend";
}

TEST_F(EngineAudioOutputTests, DefaultConfigStaysSilentUnderDeviceEnvironment)
{
    StartEngine(ApplicationConfig{}.AudioOutput, "device");
    ASSERT_NE(EngineCore::GetInstance().GetAudioSystem(), nullptr);
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, kSilentOutputNotice), 1u)
        << "GE_AUDIO_OUTPUT=device overrode the Silent default";
    EXPECT_EQ(TestLog::CountLinesContaining(m_Lines, kNullBackendNotice), 1u);
}

} // namespace
} // namespace GameEngine
