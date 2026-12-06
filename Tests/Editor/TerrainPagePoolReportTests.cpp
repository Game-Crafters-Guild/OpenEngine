#include "DebugServer/Terrain/TerrainStatsReport.h"

#include "PageStreaming/PageArrivalTimes.h"
#include "PageStreaming/PageCache.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>

using GameEngine::Editor::DescribePagePool;
using GameEngine::Editor::ReadRecordArrivals;
using GameEngine::Editor::RecordArrivalsRequest;
using GameEngine::PageStreaming::PageArrival;
using GameEngine::PageStreaming::PageArrivalTimes;
using GameEngine::PageStreaming::PageOpenWaits;
using GameEngine::PageStreaming::PagePoolCounts;

// While off, arrival says so and how to switch it on, and holds no number that could read as "no page waited".
TEST(TerrainPagePoolReport, ArrivalWhileOffHoldsNoNumberAndSaysHowToSwitchItOn)
{
    PageArrivalTimes arrivals;
    arrivals.Add(PageArrival{3, 75'000});
    const nlohmann::json arrival =
        DescribePagePool("height", PagePoolCounts{}, arrivals, PageOpenWaits{}, false, std::nullopt).at("arrival");
    EXPECT_FALSE(arrival.at("recording").get<bool>());
    EXPECT_TRUE(arrival.at("recordingSinceFrame").is_null());
    EXPECT_FALSE(arrival.contains("total"));
    EXPECT_FALSE(arrival.contains("waiting"));
    EXPECT_NE(arrival.at("note").get<std::string>().find("recordArrivals: true"), std::string::npos);
}

// In the reply that switched recording on, no Update has recorded yet: no number, and a note to call again.
TEST(TerrainPagePoolReport, ArrivalBeforeTheFirstRecordedFrameHoldsNoNumber)
{
    const nlohmann::json arrival =
        DescribePagePool("height", PagePoolCounts{}, PageArrivalTimes{}, PageOpenWaits{}, true, std::nullopt)
            .at("arrival");
    EXPECT_TRUE(arrival.at("recording").get<bool>());
    EXPECT_TRUE(arrival.at("recordingSinceFrame").is_null());
    EXPECT_FALSE(arrival.contains("waiting"));
    EXPECT_TRUE(arrival.contains("note"));
}

// While on with no arrival in the window, the median, 95th percentile and worst are null (a zero would read as "pages
// arrived at once"); the counts and the open waits still show.
TEST(TerrainPagePoolReport, ArrivalWhileOnWithAnEmptyWindowHoldsNoStatisticButTheWaits)
{
    PageOpenWaits open;
    open.Pages = 2;
    open.Oldest = PageArrival{9, 225'000};
    const nlohmann::json arrival =
        DescribePagePool("height", PagePoolCounts{}, PageArrivalTimes{}, open, true, 11).at("arrival");
    EXPECT_EQ(arrival.at("recordingSinceFrame").get<uint64_t>(), 11u);
    EXPECT_EQ(arrival.at("total").get<uint64_t>(), 0u);
    EXPECT_EQ(arrival.at("pages").get<uint32_t>(), 0u);
    for (const char* key : {"medianFrames", "p95Frames", "worstFrames", "medianMs", "p95Ms", "worstMs"})
        EXPECT_TRUE(arrival.at(key).is_null()) << key;
    EXPECT_EQ(arrival.at("waiting").get<uint32_t>(), 2u);
    EXPECT_EQ(arrival.at("oldestWaitFrames").get<uint32_t>(), 9u);
    EXPECT_DOUBLE_EQ(arrival.at("oldestWaitMs").get<double>(), 225.0);
    EXPECT_EQ(arrival.at("droppedWhileWaiting").get<uint64_t>(), 0u);
    EXPECT_FALSE(arrival.contains("note"));
}

// While on, arrival holds the first recorded frame beside every number, each under its own key: the 300 arrivals
// (2 to 301 frames, 0.5 ms more than as many ms) fill the 256-arrival window with 46 to 301 frames.
TEST(TerrainPagePoolReport, ArrivalWhileOnHoldsTheFirstRecordedFrameAndTheNumbers)
{
    PageArrivalTimes arrivals;
    for (uint32_t frames = 2; frames <= 301; ++frames)
        arrivals.Add(PageArrival{frames, frames * 1'000 + 500});
    arrivals.AddDropped(4);
    PageOpenWaits open;
    open.Pages = 2;
    open.Oldest = PageArrival{9, 225'000};
    const nlohmann::json arrival =
        DescribePagePool("height", PagePoolCounts{}, arrivals, open, true, 11).at("arrival");
    EXPECT_TRUE(arrival.at("recording").get<bool>());
    EXPECT_EQ(arrival.at("recordingSinceFrame").get<uint64_t>(), 11u);
    EXPECT_EQ(arrival.at("total").get<uint64_t>(), 300u);
    EXPECT_EQ(arrival.at("pages").get<uint32_t>(), 256u);
    EXPECT_EQ(arrival.at("medianFrames").get<uint32_t>(), 173u);
    EXPECT_EQ(arrival.at("p95Frames").get<uint32_t>(), 289u);
    EXPECT_EQ(arrival.at("worstFrames").get<uint32_t>(), 301u);
    EXPECT_DOUBLE_EQ(arrival.at("medianMs").get<double>(), 173.5);
    EXPECT_DOUBLE_EQ(arrival.at("p95Ms").get<double>(), 289.5);
    EXPECT_DOUBLE_EQ(arrival.at("worstMs").get<double>(), 301.5);
    EXPECT_EQ(arrival.at("waiting").get<uint32_t>(), 2u);
    EXPECT_EQ(arrival.at("oldestWaitFrames").get<uint32_t>(), 9u);
    EXPECT_DOUBLE_EQ(arrival.at("oldestWaitMs").get<double>(), 225.0);
    EXPECT_EQ(arrival.at("droppedWhileWaiting").get<uint64_t>(), 4u);
    EXPECT_FALSE(arrival.contains("note"));
}

// recordArrivals: a boolean switches the recording, a call without it keeps it, and any other value is
// refused with a reason that names the parameter instead of being read as a switch.
TEST(TerrainPagePoolReport, RecordArrivalsTakesABooleanAndRefusesAnythingElse)
{
    EXPECT_EQ(ReadRecordArrivals(nlohmann::json{{"recordArrivals", true}}, true).Record, std::optional<bool>(true));
    EXPECT_EQ(ReadRecordArrivals(nlohmann::json{{"recordArrivals", false}}, true).Record, std::optional<bool>(false));
    const RecordArrivalsRequest absent = ReadRecordArrivals(nlohmann::json::object(), true);
    EXPECT_FALSE(absent.Record.has_value());
    EXPECT_TRUE(absent.Refusal.empty());
    for (const nlohmann::json& value : {nlohmann::json("true"), nlohmann::json(1), nlohmann::json(nullptr)})
    {
        const RecordArrivalsRequest request = ReadRecordArrivals(nlohmann::json{{"recordArrivals", value}}, true);
        EXPECT_FALSE(request.Record.has_value()) << value.dump();
        EXPECT_NE(request.Refusal.find("'recordArrivals'"), std::string::npos) << value.dump();
    }
}

// With no terrain service nothing records page waits: a switch is refused with that reason instead of
// being dropped without a word, and a call without the parameter is not refused.
TEST(TerrainPagePoolReport, RecordArrivalsIsRefusedWhileNoTerrainServiceRuns)
{
    for (const bool record : {true, false})
    {
        const RecordArrivalsRequest request = ReadRecordArrivals(nlohmann::json{{"recordArrivals", record}}, false);
        EXPECT_FALSE(request.Record.has_value());
        EXPECT_NE(request.Refusal.find("terrain service"), std::string::npos) << request.Refusal;
    }
    EXPECT_TRUE(ReadRecordArrivals(nlohmann::json::object(), false).Refusal.empty());
}
