// The Player's --texture-list: which report it writes and when. A report whose total moved during
// the read waits for another quiet run; a wait that runs out writes the report unsettled; the
// report is written once.

#include "PlayerTextureList.h"

#include "Engine/Rendering/ResidentTextureReport.h"
#include "AssetCore/GUID.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace GameEngine
{
namespace
{

namespace fs = std::filesystem;
using Engine::Renderer::ResidentTextureReport;

constexpr uint64 kBytes = 4096;

class PlayerTextureListFile : public ::testing::Test
{
protected:
    void TearDown() override
    {
        std::error_code ignored;
        fs::remove(m_Path, ignored);
    }

    std::string Written() const
    {
        std::ifstream stream(m_Path, std::ios::binary);
        return {std::istreambuf_iterator<char>(stream), {}};
    }

    // Observes frames until the list asks for the report; returns how many frames that took.
    static uint32 ObserveUntilAsked(PlayerTextureList& list, size_t pendingTextures)
    {
        uint32 frames = 1;
        while (!list.Observe(pendingTextures, 0, kBytes))
            ++frames;
        return frames;
    }

    static ResidentTextureReport Report(bool steady)
    {
        ResidentTextureReport report;
        report.Backend = "Metal";
        report.Steady = steady;
        return report;
    }

    const fs::path m_Path = fs::temp_directory_path() / ("texture-list-" + GUID::Generate().ToString() + ".json");
};

} // namespace

TEST_F(PlayerTextureListFile, AReportWhoseTotalMovedDuringTheReadWaitsForAnotherQuietRun)
{
    PlayerTextureList list(m_Path);
    ASSERT_EQ(ObserveUntilAsked(list, 0), PlayerTextureListSettle::kQuietFrames + 1);
    list.Take(Report(false), 61);
    EXPECT_TRUE(list.IsWaiting());
    EXPECT_FALSE(fs::exists(m_Path)) << "an unsteady read inside the wait writes nothing";

    EXPECT_EQ(ObserveUntilAsked(list, 0), PlayerTextureListSettle::kQuietFrames);
    list.Take(Report(true), 121);
    EXPECT_FALSE(list.IsWaiting());
    const std::string json = Written();
    EXPECT_NE(json.find("\"frame\": 121"), std::string::npos) << json;
    EXPECT_NE(json.find("\"settled\": true"), std::string::npos) << json;
}

TEST_F(PlayerTextureListFile, AWaitThatRunsOutWritesTheReportOnceAndUnsettled)
{
    for (const bool steady : {false, true})
    {
        SCOPED_TRACE(steady ? "steady read" : "unsteady read");
        PlayerTextureList list(m_Path);
        ASSERT_EQ(ObserveUntilAsked(list, 1), PlayerTextureListSettle::kMaxFrames);
        list.Take(Report(steady), PlayerTextureListSettle::kMaxFrames);
        EXPECT_FALSE(list.IsWaiting()) << "the report is written once";
        const std::string json = Written();
        EXPECT_NE(json.find("\"settled\": false"), std::string::npos) << json;
        EXPECT_NE(json.find(steady ? "\"steady\": true" : "\"steady\": false"), std::string::npos) << json;
    }
}

TEST(PlayerTextureList, AnEmptyPathAsksForNoReport)
{
    EXPECT_FALSE(PlayerTextureList("").IsWaiting());
}

} // namespace GameEngine
