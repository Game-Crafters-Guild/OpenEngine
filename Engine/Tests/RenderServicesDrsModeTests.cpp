// RenderServices dynamic-resolution mode state machine. The controller's
// control law is pinned in DynamicResolutionControllerTests; these tests pin
// the layer ABOVE it — mode transitions, the Off (Native) scale pin, the
// once-per-app-frame tick dedup, and the warn-once latching — which is where
// the 2026-07-24 adversarial review found every defect. None of these paths
// touch the device, so a bare RenderServices instance suffices.

#include "Engine/Rendering/RenderServices.h"
#include "Engine/Settings/PlayerQualitySettings.h"

#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using GameEngine::Engine::Renderer::DynamicResolutionConfig;
using GameEngine::Engine::Renderer::DynamicResolutionMode;
using GameEngine::Engine::Renderer::DynamicResolutionSample;
using GameEngine::Engine::Renderer::RenderServices;

namespace
{

DynamicResolutionSample MakeSample(float gpuMs)
{
    DynamicResolutionSample s{};
    s.GpuMs = gpuMs;
    s.Valid = true;
    // AppliedScale 0 = unknown: the controller falls back to its own scale,
    // which is exact here (no even-pixel snap in a headless test).
    return s;
}

// Response detection off (a constant synthetic cost reads as a dead lever and
// the detector would hand the resolution back, masking the mechanic under
// test); short dwell so a handful of ticks crosses the whole scale range.
DynamicResolutionConfig SaturationConfig()
{
    DynamicResolutionConfig c{};
    c.TargetGpuMs = 10.0f;
    c.DwellSeconds = 0.05f;
    c.MinUsefulSavingFraction = 0.0f;
    return c;
}

// Drive the controller with a constant heavy cost for `ticks` app frames.
uint64_t DriveHeavy(RenderServices& rs, uint64_t epoch, int ticks)
{
    for (int i = 0; i < ticks; ++i)
        rs.UpdateDynamicResolution(MakeSample(50.0f), 0.1f, epoch++);
    return epoch;
}

} // namespace

// The review's blocker: at startup the persisted slider value is applied
// BEFORE the mode resolves, and the default mode is already Off — so the
// resolve is a same-mode call. It must still pin the Native scale, or a
// project that used Fixed once and then chose Native silently keeps upscaling
// at the leftover persisted scale after every restart.
TEST(RenderServicesDrsMode, OffResolvedAtStartupPinsNativeScale)
{
    RenderServices rs;
    ASSERT_EQ(rs.GetDynamicResolutionMode(), DynamicResolutionMode::Off);

    rs.SetDefaultRenderScale(0.76f); // persisted rendering.taaRenderScale, applied first
    ASSERT_FLOAT_EQ(rs.GetDefaultRenderScale(), 0.76f);

    rs.SetDynamicResolutionMode(DynamicResolutionMode::Off); // startup mode resolve
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 1.0f)
        << "Native must pin the scale even when the mode is already Off";
}

TEST(RenderServicesDrsMode, StartupFixedKeepsPersistedScaleAndOffPinsIt)
{
    RenderServices rs;
    rs.SetDefaultRenderScale(0.76f);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 0.76f);

    rs.SetDynamicResolutionMode(DynamicResolutionMode::Off);
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 1.0f);
}

TEST(RenderServicesDrsMode, StartupDynamicStartsAtPersistedScaleAndFixedRestoresIt)
{
    RenderServices rs;
    rs.SetDefaultRenderScale(0.76f);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 0.76f);

    rs.SetDynamicResolutionMode(DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 0.76f);
}

// Leaving Dynamic restores the scale captured at entry — and an explicit set
// AFTER the mode switch wins. The settings panel relies on exactly this order
// (mode first, then re-apply the persisted file value) so that a slider moved
// during Dynamic — persisted but deliberately not applied — is not clobbered
// by the stale entry capture.
TEST(RenderServicesDrsMode, LeavingDynamicRestoresEntryScaleThenExplicitSetWins)
{
    RenderServices rs;
    rs.SetDefaultRenderScale(0.8f);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Fixed);
    rs.SetDynamicResolutionConfig(SaturationConfig());
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);

    DriveHeavy(rs, 1, 60);
    ASSERT_LT(rs.GetDefaultRenderScale(), 0.8f) << "the controller never moved the scale";

    rs.SetDynamicResolutionMode(DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 0.8f) << "Dynamic exit must restore the entry scale";

    rs.SetDefaultRenderScale(0.7f); // the panel's file re-apply, after the mode switch
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 0.7f);
}

// The multi-window contract: the dedup key is the spine's app-frame epoch, so
// a second window declaring in the same app frame must not tick the controller
// again (pre-fix, per-window RGFrame counters let it through and dwell/slew/
// EMA ran at N× real time with N windows).
TEST(RenderServicesDrsMode, UpdateDedupsOnAppFrameEpoch)
{
    RenderServices rs;
    rs.SetDynamicResolutionConfig(SaturationConfig());
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);

    rs.UpdateDynamicResolution(MakeSample(20.0f), 0.05f, 7);
    const auto& stats = rs.GetDynamicResolutionStats();
    ASSERT_EQ(stats.Ticks, 1u);
    const float smoothedAfterFirst = stats.SmoothedGpuMs;
    ASSERT_GT(smoothedAfterFirst, 0.0f);

    // Second window, same app frame: ignored entirely.
    rs.UpdateDynamicResolution(MakeSample(100.0f), 0.05f, 7);
    EXPECT_EQ(stats.Ticks, 1u);
    EXPECT_FLOAT_EQ(stats.SmoothedGpuMs, smoothedAfterFirst);

    // Next app frame: accepted.
    rs.UpdateDynamicResolution(MakeSample(100.0f), 0.05f, 8);
    EXPECT_EQ(stats.Ticks, 2u);
    EXPECT_GT(stats.SmoothedGpuMs, smoothedAfterFirst);
}

// A mode change resets the dedup key: re-entering Dynamic on the same epoch
// value as the last pre-transition tick must not swallow the fresh episode's
// first tick.
TEST(RenderServicesDrsMode, ModeChangeResetsTickDedup)
{
    RenderServices rs;
    rs.SetDynamicResolutionConfig(SaturationConfig());
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);
    rs.UpdateDynamicResolution(MakeSample(20.0f), 0.05f, 5);
    ASSERT_EQ(rs.GetDynamicResolutionStats().Ticks, 1u);

    rs.SetDynamicResolutionMode(DynamicResolutionMode::Off);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic); // Reset() zeroes Stats

    rs.UpdateDynamicResolution(MakeSample(20.0f), 0.05f, 5);
    EXPECT_EQ(rs.GetDynamicResolutionStats().Ticks, 1u);
    EXPECT_GT(rs.GetDynamicResolutionStats().SmoothedGpuMs, 0.0f)
        << "the first tick of the new episode was swallowed by a stale dedup key";
}

// The unreachable-target notice latches for the episode: exactly one log line
// no matter how long the condition persists, re-armed only by a config or mode
// change (re-arming on the condition dipping false produced 7 identical lines
// in 2 s during the 2026-07-24 gate-scene run).
TEST(RenderServicesDrsMode, UnreachableWarningLatchesUntilConfigOrModeChange)
{
    Logger::Log::Initialize({});
    // The log is delivered on its own thread: deliver the warnings of earlier tests before the sink listens.
    Logger::Log::Flush();
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto warningCount = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [warningCount](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("dynamic resolution is at its minimum scale") !=
                std::string::npos)
                warningCount->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    RenderServices rs;
    rs.SetDynamicResolutionConfig(SaturationConfig());
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);

    // 50 ms against a 10 ms target saturates at MinScale and stays over.
    uint64_t epoch = DriveHeavy(rs, 1, 60);
    ASSERT_TRUE(rs.GetDynamicResolutionStats().SaturatedLow);
    Logger::Log::Flush();
    EXPECT_EQ(warningCount->load(), 1);

    // The condition persists — the notice must not repeat.
    epoch = DriveHeavy(rs, epoch, 60);
    Logger::Log::Flush();
    EXPECT_EQ(warningCount->load(), 1);

    // A config change re-arms the episode.
    rs.SetDynamicResolutionConfig(SaturationConfig());
    epoch = DriveHeavy(rs, epoch, 60);
    Logger::Log::Flush();
    EXPECT_EQ(warningCount->load(), 2);

    // So does a mode round-trip.
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Off);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);
    DriveHeavy(rs, epoch, 60);
    Logger::Log::Flush();
    EXPECT_EQ(warningCount->load(), 3);

    sinkPtr->UnregisterCallback(callbackId);
}

// The density factor: on a screen with two pixels per point the world is drawn at one pixel per point unless the
// game asks for full density. The factor applies to the engine default and to a view's own scale alike.
TEST(RenderServicesPixelDensity, DensityTwoDrawsTheWorldAtOnePixelPerPointUnlessFullDensityIsOn)
{
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    constexpr GameEngine::Rendering::ViewId kOverriddenView = 8u;
    RenderServices rs;
    rs.Views().SetViewRenderScale(kOverriddenView, 0.8f);
    rs.SetPixelDensity(2.0f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 0.5f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kOverriddenView), 0.4f);

    rs.SetDrawWorldAtFullDensity(true);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 1.0f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kOverriddenView), 0.8f);
}

// A screen with one pixel per point, or fewer (a web canvas whose pixel ratio is capped below 1), resolves every
// scale to exactly the value it resolves to without a density, with the setting off and on.
TEST(RenderServicesPixelDensity, DensityOneOrLessLeavesEveryScaleExactlyAsItWas)
{
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    constexpr GameEngine::Rendering::ViewId kOverriddenView = 8u;
    for (const float density : {1.0f, 0.8f})
        for (const bool fullDensity : {false, true})
            for (const float scale : {0.25f, 0.5f, 0.76f, 1.0f, 1.5f, 2.0f})
            {
                RenderServices rs;
                rs.SetPixelDensity(density);
                rs.SetDrawWorldAtFullDensity(fullDensity);
                rs.SetDefaultRenderScale(scale);
                rs.Views().SetViewRenderScale(kOverriddenView, scale);
                EXPECT_EQ(rs.ResolveViewRenderScale(kView), scale) << density << " " << fullDensity;
                EXPECT_EQ(rs.ResolveViewRenderScale(kOverriddenView), scale) << density << " " << fullDensity;
            }
}

// The quality scale and the density factor multiply, and only the product is clamped: 0.5 x 0.5 is not refused at
// the 0.25 floor, a product under the floor stops at it, and supersampling at 2.0 on a 2x screen draws every pixel.
TEST(RenderServicesPixelDensity, QualityScaleAndDensityComposeAndOnlyTheProductIsClamped)
{
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    RenderServices rs;
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Fixed);
    rs.SetPixelDensity(2.0f);
    rs.SetDefaultRenderScale(0.5f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 0.25f);
    rs.SetDefaultRenderScale(0.25f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), GameEngine::Engine::Renderer::kMinRenderScale);
    rs.SetDefaultRenderScale(2.0f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 1.0f);
    rs.SetPixelDensity(3.0f);
    rs.SetDefaultRenderScale(0.5f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), GameEngine::Engine::Renderer::kMinRenderScale);
}

// Native, Fixed and Dynamic keep their meaning: each sets the quality scale as before, and the density factor
// applies on top without being written into it.
TEST(RenderServicesPixelDensity, NativeFixedAndDynamicKeepTheirMeaningUnderTheDensityFactor)
{
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    RenderServices rs;
    rs.SetPixelDensity(2.0f);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Off);
    EXPECT_EQ(rs.GetDefaultRenderScale(), 1.0f) << "Native still pins the quality scale";
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 0.5f);

    rs.SetDefaultRenderScale(0.76f);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 0.76f);
    EXPECT_FLOAT_EQ(rs.ResolveViewRenderScale(kView), 0.38f);

    rs.SetDynamicResolutionConfig(SaturationConfig());
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);
    DriveHeavy(rs, 1, 60);
    const float driven = rs.GetDefaultRenderScale();
    ASSERT_LT(driven, 0.76f) << "the controller never moved the scale";
    EXPECT_FLOAT_EQ(rs.ResolveViewRenderScale(kView),
                    std::max(driven / 2.0f, GameEngine::Engine::Renderer::kMinRenderScale));

    rs.SetDynamicResolutionMode(DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(rs.GetDefaultRenderScale(), 0.76f) << "leaving Dynamic restores the Fixed scale set before Dynamic";
}

// At density 2 the pipeline reports the ratio it drew the world at, which is half the quality scale. Dynamic
// resolution fits its response against the quality scale it controls, so the saving it predicts over its range is
// the saving that range gives at this density.
TEST(RenderServicesPixelDensity, DynamicResolutionFitsItsResponseAgainstTheQualityScaleItControls)
{
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    constexpr float kUnscalableMs = 6.0f;
    constexpr float kWorldAtEveryPixelMs = 20.0f;
    RenderServices rs;
    rs.SetPixelDensity(2.0f);
    DynamicResolutionConfig config = SaturationConfig();
    config.TargetGpuMs = 6.5f; // just above the unscalable cost, so the controller visits the whole range
    rs.SetDynamicResolutionConfig(config);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);

    for (uint64_t epoch = 1; epoch <= 2000; ++epoch)
    {
        const float drawn = rs.ResolveViewRenderScale(kView);
        DynamicResolutionSample sample = MakeSample(kUnscalableMs + kWorldAtEveryPixelMs * drawn * drawn);
        sample.AppliedScale = drawn;
        rs.UpdateDynamicResolution(sample, 1.0f / 60.0f, epoch);
    }

    const auto& stats = rs.GetDynamicResolutionStats();
    ASSERT_TRUE(stats.ResponseFitValid);
    const float density = 2.0f;
    const float expectedSaving = kWorldAtEveryPixelMs / (density * density) *
                                 (config.MaxScale * config.MaxScale - config.MinScale * config.MinScale);
    EXPECT_NEAR(stats.EstimatedFullRangeSavingMs, expectedSaving, 0.2f * expectedSaving)
        << "a saving four times too large means the fit used the drawn ratio, not the quality scale";
}

// The host sets the density every frame, so a window moved to a screen of another density resolves its new scale
// on the next frame, and back. A density that is not known draws every pixel.
TEST(RenderServicesPixelDensity, ADensityChangeIsFollowedOnTheNextResolve)
{
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    RenderServices rs;
    rs.SetPixelDensity(2.0f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 0.5f);
    rs.SetPixelDensity(1.0f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 1.0f);
    rs.SetPixelDensity(2.0f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 0.5f);
    rs.SetPixelDensity(0.0f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 1.0f) << "a density that is not known draws every pixel";
}

// Full density is off until a game turns it on: in the player settings a game starts from, and in the renderer
// before any setting is applied.
TEST(RenderServicesPixelDensity, FullDensityIsOffByDefaultInThePlayerSettingsAndTheRenderer)
{
    EXPECT_FALSE(GameEngine::Settings::PlayerQualitySettings{}.DrawWorldAtFullDensity) << "the player settings' default";
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    RenderServices rs;
    rs.SetPixelDensity(2.0f);
    EXPECT_EQ(rs.ResolveViewRenderScale(kView), 0.5f) << "the renderer's default before any setting is applied";
}

namespace
{

// Drives dynamic resolution for `frames` app frames with a cost of `unscalableMs` plus `worldAtEveryPixelMs` times the
// share of the drawable's pixels the world is drawn at. Returns the next epoch.
uint64_t DriveWorldCost(RenderServices& rs, uint64_t epoch, int frames, float unscalableMs, float worldAtEveryPixelMs)
{
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    for (int i = 0; i < frames; ++i, ++epoch)
    {
        const float drawn = rs.ResolveViewRenderScale(kView);
        DynamicResolutionSample sample = MakeSample(unscalableMs + worldAtEveryPixelMs * drawn * drawn);
        sample.AppliedScale = drawn;
        rs.UpdateDynamicResolution(sample, 1.0f / 60.0f, epoch);
    }
    return epoch;
}

} // namespace

// Above two pixels per point the world's lowest scale (kMinRenderScale) binds before the controller's own minimum.
// Dynamic resolution then controls only the scales the world can be drawn at: the scale it sets is the drawn ratio
// times the density, and the saving it predicts is the saving of that range. The game's config keeps its minimum.
TEST(RenderServicesPixelDensity, DynamicResolutionAtDensityThreeControlsOnlyTheScalesTheWorldCanBeDrawnAt)
{
    constexpr GameEngine::Rendering::ViewId kView = 7u;
    constexpr float kDensity = 3.0f;
    constexpr float kWorldAtEveryPixelMs = 20.0f;
    RenderServices rs;
    rs.SetPixelDensity(kDensity);
    DynamicResolutionConfig config = SaturationConfig();
    config.TargetGpuMs = 6.5f; // under the cost at the lowest scale, so the controller goes to its minimum
    rs.SetDynamicResolutionConfig(config);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);
    DriveWorldCost(rs, 1, 2000, 6.0f, kWorldAtEveryPixelMs);

    const float lowest = GameEngine::Engine::Renderer::kMinRenderScale * kDensity;
    EXPECT_GE(rs.GetDefaultRenderScale(), lowest) << "the controller set a scale the world cannot be drawn at";
    EXPECT_FLOAT_EQ(rs.ResolveViewRenderScale(kView) * kDensity, rs.GetDefaultRenderScale());
    EXPECT_FLOAT_EQ(rs.GetDynamicResolutionConfig().MinScale, config.MinScale) << "the floor is not the game's config";
    const auto& stats = rs.GetDynamicResolutionStats();
    ASSERT_TRUE(stats.ResponseFitValid);
    const float expectedSaving =
        kWorldAtEveryPixelMs / (kDensity * kDensity) * (config.MaxScale * config.MaxScale - lowest * lowest);
    EXPECT_NEAR(stats.EstimatedFullRangeSavingMs, expectedSaving, 0.2f * expectedSaving)
        << "a saving about 1.7 times too large means the controller counts scales under the world's lowest scale";
}

// The warning at the minimum scale prints the controller's minimum. When the density raised it above the game's
// minimum (density 2.8: 0.25 x 2.8 = 0.70 against 0.5), the warning says so. At density 3 the raised minimum is the
// next rung of the 0.02 ladder above 0.75 (0.76), which the controller can reach. At density 2 the raised minimum is
// 0.5, which is the controller's own lowest minimum, so it is never above the game's.
TEST(RenderServicesPixelDensity, TheMinimumScaleWarningSaysWhenTheDensityRaisedTheMinimum)
{
    Logger::Log::Initialize({});
    // The log is delivered on its own thread: deliver the warnings of earlier tests before the sink listens.
    Logger::Log::Flush();
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto warnings = std::make_shared<std::vector<std::string>>();
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [warnings](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("dynamic resolution is at its minimum scale") != std::string::npos)
                warnings->push_back(msg.Message);
        });
    Logger::Log::AddSink(std::move(sink));

    constexpr const char* kSuffix = ", the lowest scale this screen's density allows)";
    struct Case
    {
        float Density;
        bool FullDensity;
        const char* PrintedMinimum;
        bool SaysDensity;
    };
    for (const Case& c : {Case{2.8f, false, "(0.70", true}, Case{2.0f, false, "(0.50", false},
                          Case{1.0f, false, "(0.50", false}, Case{2.8f, true, "(0.50", false},
                          Case{3.0f, false, "(0.76", true}})
    {
        warnings->clear();
        RenderServices rs;
        rs.SetPixelDensity(c.Density);
        rs.SetDrawWorldAtFullDensity(c.FullDensity);
        rs.SetDynamicResolutionConfig(SaturationConfig());
        rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);
        DriveHeavy(rs, 1, 60);
        ASSERT_TRUE(rs.GetDynamicResolutionStats().SaturatedLow) << c.Density << " " << c.FullDensity;
        Logger::Log::Flush();
        ASSERT_EQ(warnings->size(), 1u) << c.Density << " " << c.FullDensity;
        const std::string& text = warnings->front();
        EXPECT_NE(text.find(c.PrintedMinimum), std::string::npos) << text;
        EXPECT_EQ(text.find(kSuffix) != std::string::npos, c.SaysDensity) << text;
    }

    sinkPtr->UnregisterCallback(callbackId);
}

// The cost the controller learns for a scale changes with the density and with the full-density setting (four times
// the cost per scale step at full density on a 2x screen). A change drops what it learnt under the old density.
TEST(RenderServicesPixelDensity, ADensityChangeDropsTheResponseLearntUnderTheOldDensity)
{
    constexpr float kWorldAtEveryPixelMs = 20.0f;
    RenderServices rs;
    rs.SetPixelDensity(2.0f);
    DynamicResolutionConfig config = SaturationConfig();
    config.TargetGpuMs = 6.5f; // just above the unscalable cost, so the controller visits the whole range
    rs.SetDynamicResolutionConfig(config);
    rs.SetDynamicResolutionMode(DynamicResolutionMode::Dynamic);
    const uint64_t epoch = DriveWorldCost(rs, 1, 2000, 6.0f, kWorldAtEveryPixelMs);
    ASSERT_TRUE(rs.GetDynamicResolutionStats().ResponseFitValid) << "nothing was learnt at density 2";

    rs.SetDrawWorldAtFullDensity(true);
    DriveWorldCost(rs, epoch, 1, 6.0f, kWorldAtEveryPixelMs);
    EXPECT_FALSE(rs.GetDynamicResolutionStats().ResponseFitValid) << "the response learnt at density 2 is kept";
}
