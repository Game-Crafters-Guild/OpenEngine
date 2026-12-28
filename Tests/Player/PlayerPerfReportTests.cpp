#include "PlayerPerfReport.h"

#include <array>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace
{
using Frame = Rendering::RenderGraph::RGFrame;
using State = Frame::RGPassStatisticsState;
constexpr PlayerPipelineStatistics kEnabled{.Requested = true, .Supported = true, .Enabled = true};

TEST(PlayerPerfReport, StatisticsKeepThePassAndProducerJoinAndMeasuredZero)
{
    Frame::RGProfilingSnapshot snapshot;
    snapshot.ResolveStats.Frame = 12;
    snapshot.Passes.emplace_back().StatisticsState = State::NotGraphicsQueue;
    auto& pass = snapshot.Passes.emplace_back();
    pass.PassId = 0;
    pass.StatisticsState = State::Measured;
    pass.Statistics = {1, 2, 3, 4, 5, 6, 0};
    auto& scope = snapshot.Scopes.emplace_back();
    scope.PassRow = 1;
    scope.StatisticsState = State::Measured;
    scope.Statistics.FragmentShaderInvocations = 4;
    const std::array<uint8_t, 1> queues{1};

    const auto report = DescribePlayerGpuProfile(12, queues, snapshot, kEnabled);
    EXPECT_EQ(report.at("graphFrame"), 12u);
    const auto& parent = report.at("passes").at(1);
    EXPECT_EQ(parent.at("declaredQueue"), 1u);
    ASSERT_TRUE(parent.contains("stats"));
    const nlohmann::json expected = {{"inputAssemblyVertices", 1}, {"inputAssemblyPrimitives", 2},
                                     {"vertexShaderInvocations", 3}, {"clippingInvocations", 4},
                                     {"clippingPrimitives", 5}, {"fragmentShaderInvocations", 6},
                                     {"computeShaderInvocations", 0}};
    EXPECT_EQ(parent.at("stats"), expected);
    EXPECT_FALSE(parent.contains("statsMissing"));
    const auto& producer = report.at("scopes").at(0);
    EXPECT_EQ(producer.at("passRow"), 1u);
    EXPECT_EQ(producer.at("stats").at("fragmentShaderInvocations"), 4u);
    EXPECT_EQ(report.at("pipelineStatistics").at("measuredPasses"), 1u);
    EXPECT_EQ(report.at("pipelineStatistics").at("measuredScopes"), 1u);
}

TEST(PlayerPerfReport, MissingStatisticsNeverPublishStaleCounters)
{
    Frame::RGProfilingSnapshot snapshot;
    snapshot.ResolveStats.Frame = 17;
    snapshot.Passes.emplace_back().StatisticsState = State::NotGraphicsQueue;
    snapshot.Passes.emplace_back().StatisticsState = State::QueriesUsedUp;
    snapshot.Passes.emplace_back().StatisticsState = State::NotReady;
    auto& scope = snapshot.Scopes.emplace_back();
    scope.PassRow = 2;
    scope.StatisticsState = State::NotReady;
    scope.Statistics.FragmentShaderInvocations = 99;

    const auto report = DescribePlayerGpuProfile(17, {}, snapshot, kEnabled);
    snapshot.Passes.back().StatisticsState = State::Measured;
    EXPECT_TRUE(DescribePlayerGpuProfile(18, {}, snapshot, kEnabled).is_null());
    const auto& passes = report.at("passes");
    ASSERT_TRUE(passes.at(0).contains("statsMissing"));
    EXPECT_EQ(passes.at(0).at("statsMissing"), "notGraphicsQueue");
    EXPECT_EQ(passes.at(1).at("statsMissing"), "queriesUsedUp");
    EXPECT_EQ(passes.at(2).at("statsMissing"), "notReady");
    for (const auto& pass : passes)
        EXPECT_FALSE(pass.contains("stats"));
    EXPECT_EQ(report.at("scopes").at(0).at("statsMissing"), "notReady");
    EXPECT_FALSE(report.at("scopes").at(0).contains("stats"));
    EXPECT_EQ(report.at("pipelineStatistics").at("measuredPasses"), 0u);
    EXPECT_EQ(report.at("pipelineStatistics").at("measuredScopes"), 0u);
}

TEST(PlayerPerfReport, UnsupportedDeviceReportsMissingCountersOnlyWhenRequested)
{
    Frame::RGProfilingSnapshot snapshot;
    snapshot.ResolveStats.Frame = 5;
    snapshot.Passes.emplace_back();
    const auto normal = DescribePlayerGpuProfile(5, {}, snapshot, {});
    EXPECT_FALSE(normal.contains("pipelineStatistics"));
    EXPECT_FALSE(normal.at("passes").at(0).contains("stats"));
    EXPECT_FALSE(normal.at("passes").at(0).contains("statsMissing"));
    const auto unavailable = DescribePlayerGpuProfile(5, {}, snapshot, {.Requested = true});
    ASSERT_TRUE(unavailable.at("passes").at(0).contains("statsMissing"));
    EXPECT_EQ(unavailable.at("passes").at(0).at("statsMissing"), "unsupported");
    EXPECT_FALSE(unavailable.at("passes").at(0).contains("stats"));
}
} // namespace
} // namespace GameEngine
