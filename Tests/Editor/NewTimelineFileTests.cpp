// The timeline files of the Animation window: the file that the New Timeline command writes loads
// in the run time, and a file that the loader refuses does not open and the log says why.

#include "Animation/AnimationTimeline.h"
#include "Animation/TimelineSerializer.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Panels/Animation/AnimationWindowPanel.h"
#include "Panels/TimeComposite/TimeCompositeModel.h"
#include "TestTempDir.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;

TEST(NewTimelineFile, TheFileTheNewTimelineCommandWritesLoadsInTheRunTime)
{
    // AnimationWindowPanel::CreateNewTimelineAtPath writes this document for a new timeline.
    const nlohmann::json written = SerializeTimeCompositeModel(TimeCompositeModel{});

    Animation::Timeline timeline;
    std::string error;
    EXPECT_TRUE(Animation::LoadTimelineFromJson(written, timeline, &error)) << error;
    EXPECT_TRUE(timeline.Tracks.empty());
}

TEST(TimelineFileOpen, ARefusedFileDoesNotOpenAndTheLogSaysWhy)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("timeline_open_refused");
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "Glow.timeline";
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        << R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": "yes"}]})";

    AnimationWindowPanel panel;
    std::vector<std::string> lines;
    bool opened = true;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        Logger::Log::Error("capture live");
        opened = panel.OpenTimeline(path);
        Logger::Log::Flush();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    EXPECT_FALSE(opened);
    ASSERT_NE(std::find(lines.begin(), lines.end(), "capture live"), lines.end()) << "the log capture saw nothing";
    const std::string line = TestLog::FirstLineContaining(lines, "does not open");
    EXPECT_NE(line.find("Glow.timeline"), std::string::npos) << line;
    EXPECT_NE(line.find("'enabled' is a string; write it as true or false"), std::string::npos) << line;
}

TEST(TimelineFileOpen, ARefusedOpenKeepsTheOpenTimelineAndSaveDoesNotEmptyIt)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("timeline_open_keeps");
    std::filesystem::create_directories(dir);
    const std::filesystem::path pathA = dir / "A.timeline";
    const std::filesystem::path pathB = dir / "B.timeline";
    std::ofstream(pathA, std::ios::binary | std::ios::trunc)
        << R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": true}]})";
    std::ofstream(pathB, std::ios::binary | std::ios::trunc)
        << R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": "yes"}]})";

    AnimationWindowPanel panel;
    const bool openedA = panel.OpenTimeline(pathA);
    const bool openedB = panel.OpenTimeline(pathB);
    const bool saved = panel.SaveCurrentTimeline();

    std::string text;
    {
        std::ifstream file(pathA, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    EXPECT_TRUE(openedA);
    EXPECT_FALSE(openedB);
    EXPECT_TRUE(saved);
    Animation::Timeline timeline;
    std::string error;
    ASSERT_TRUE(Animation::LoadTimelineFromJson(nlohmann::json::parse(text), timeline, &error)) << error;
    ASSERT_EQ(timeline.Tracks.size(), 1u);
    EXPECT_EQ(timeline.Tracks.front().Name, "Glow");
}
