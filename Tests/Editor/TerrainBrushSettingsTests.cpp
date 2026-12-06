// The Terrain Brush's settings: a sculpt dab adds the strength in meters a second times the time the
// brush rests, so the height of a stroke follows how long it is held and not how many pointer events
// it gets; the brush keys change the one state the brush bar shows; on a planet the brush takes only Raise and
// Lower; a pinned modifier stays pinned only while the mode and the material are ones it serves.

#include "Terrain/TerrainBrush/TerrainBrushSettings.h"

#include <gtest/gtest.h>

using GameEngine::Editor::SceneTools::TerrainBrushMode;
using GameEngine::Editor::SceneTools::TerrainBrushSettings;
using GameEngine::Editor::SceneTools::TerrainStrokeSurface;

namespace
{

constexpr TerrainStrokeSurface kHandZone = TerrainStrokeSurface::HandZone;

// A millimeter: the error of summing many short dabs in float.
constexpr float kMeterTolerance = 0.001f;

// The center height of a stroke held `seconds` at one spot that gets `events` pointer events, each
// one dab for the time since the one before.
float StrokeCenterHeight(const TerrainBrushSettings& settings, float seconds, int events)
{
    float height = 0.0f;
    for (int i = 0; i < events; ++i)
        height += settings.SculptHeight(seconds / static_cast<float>(events));
    return height;
}

} // namespace

TEST(TerrainBrushSettings, TheDefaultRaiseHeldOneSecondMakesAHillOfTheDefaultStrength)
{
    const TerrainBrushSettings settings;
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Raise);
    EXPECT_NEAR(StrokeCenterHeight(settings, 1.0f, 60), TerrainBrushSettings::kDefaultSculptStrength, kMeterTolerance);
    // 6 m a second: a short hold makes a hill a person reads as a hill next to the default 8 m brush, higher than a
    // step and lower than the brush is wide.
    EXPECT_FLOAT_EQ(TerrainBrushSettings::kDefaultSculptStrength, 6.0f);
    EXPECT_GE(TerrainBrushSettings::kDefaultSculptStrength, 1.0f);
    EXPECT_LE(TerrainBrushSettings::kDefaultSculptStrength, 2.0f * TerrainBrushSettings::kDefaultRadius);
}

TEST(TerrainBrushSettings, FourShortDragsAddTheSameHeightAtAnyPointerEventRate)
{
    const TerrainBrushSettings settings;
    constexpr float kDragSeconds = 0.4f;
    constexpr int kDrags = 4;
    const float expected = kDrags * kDragSeconds * TerrainBrushSettings::kDefaultSculptStrength;
    for (const int eventsPerDrag : {1, 9, 48, 240})
        EXPECT_NEAR(kDrags * StrokeCenterHeight(settings, kDragSeconds, eventsPerDrag), expected, kMeterTolerance)
            << eventsPerDrag << " pointer events a drag";
}

TEST(TerrainBrushSettings, EachBrushKeyChangesTheStateItNames)
{
    TerrainBrushSettings settings;
    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kLargerKey, kHandZone));
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius + TerrainBrushSettings::kRadiusStep);
    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kSmallerKey, kHandZone));
    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kSmallerKey, kHandZone));
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius - TerrainBrushSettings::kRadiusStep);

    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kStrongerKey, kHandZone));
    EXPECT_FLOAT_EQ(settings.GetStrength(),
                    TerrainBrushSettings::kDefaultSculptStrength + TerrainBrushSettings::kSculptStrengthStep);

    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kLowerKey, kHandZone));
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Lower);
    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kPaintKey, kHandZone));
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Paint);
    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kRaiseKey, kHandZone));
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Raise);

    EXPECT_FALSE(settings.ApplyKey('q', kHandZone));
}

TEST(TerrainBrushSettings, ABrushThatArrivesOnAPlanetInPaintBecomesRaiseAndStaysRaiseBackOnAFlatTerrain)
{
    TerrainBrushSettings settings;
    settings.SetMode(TerrainBrushMode::Paint);
    settings.KeepToSurface(kHandZone);
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Paint) << "a flat terrain took Paint away";

    settings.KeepToSurface(TerrainStrokeSurface::Planet);
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Raise) << "the brush stays in Paint on a planet, which it cannot paint";
    settings.KeepToSurface(kHandZone);
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Raise) << "the way back to a flat terrain restored Paint";

    settings.SetMode(TerrainBrushMode::Lower);
    settings.KeepToSurface(TerrainStrokeSurface::Planet);
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Lower) << "a planet changed Lower, which it takes";
}

TEST(TerrainBrushSettings, OnAPlanetThePaintKeyDoesNothingAndTheOtherKeysWork)
{
    TerrainBrushSettings settings;
    EXPECT_FALSE(settings.ApplyKey(TerrainBrushSettings::kPaintKey, TerrainStrokeSurface::Planet));
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Raise) << "the Paint key selected Paint on a planet";
    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kLowerKey, TerrainStrokeSurface::Planet));
    EXPECT_EQ(settings.GetMode(), TerrainBrushMode::Lower);
    EXPECT_TRUE(settings.ApplyKey(TerrainBrushSettings::kLargerKey, TerrainStrokeSurface::Planet));
    EXPECT_FLOAT_EQ(settings.GetRadius(), TerrainBrushSettings::kDefaultRadius + TerrainBrushSettings::kRadiusStep);
}

TEST(TerrainBrushSettings, PaintStrengthIsAnOpacityKeptApartFromTheSculptStrength)
{
    TerrainBrushSettings settings;
    settings.SetMode(TerrainBrushMode::Paint);
    EXPECT_FLOAT_EQ(settings.GetStrength(), TerrainBrushSettings::kDefaultPaintOpacity);
    settings.ApplyKey(TerrainBrushSettings::kWeakerKey, kHandZone);
    EXPECT_FLOAT_EQ(settings.GetPaintOpacity(),
                    TerrainBrushSettings::kDefaultPaintOpacity - TerrainBrushSettings::kPaintOpacityStep);
    settings.SetStrength(5.0f);
    EXPECT_FLOAT_EQ(settings.GetPaintOpacity(), TerrainBrushSettings::kMaxPaintOpacity) << "an opacity stops at 1";

    settings.SetMode(TerrainBrushMode::Raise);
    EXPECT_FLOAT_EQ(settings.GetStrength(), TerrainBrushSettings::kDefaultSculptStrength)
        << "a paint key changed the sculpt strength";
}

TEST(TerrainBrushSettings, APinEndsWhenTheModeOrTheMaterialChangesToOneThePinnedModifierDoesNotServe)
{
    const GameEngine::ECS::EntityHandle sculpt(7, 1);
    const GameEngine::ECS::EntityHandle dirt(8, 1);
    constexpr GameEngine::ECS::EntityHandleRun kRun{3u, 1u};
    TerrainBrushSettings settings;
    settings.PinZone(sculpt, kRun);
    EXPECT_FALSE(settings.GetPinnedZone({kRun.WorldId + 1u, kRun.Epoch}).IsValid())
        << "a pin matched another world with the same epoch";
    EXPECT_FALSE(settings.GetPinnedZone({}).IsValid()) << "a pin matched an invalid handle run";
    settings.SetMode(TerrainBrushMode::Lower);
    EXPECT_EQ(settings.GetPinnedZone(kRun), sculpt) << "Raise and Lower write the same Hand Sculpt";
    settings.SetPaintLayer(0);
    EXPECT_EQ(settings.GetPinnedZone(kRun), sculpt) << "a material change ended a Hand Sculpt pin";
    settings.SetMode(TerrainBrushMode::Paint);
    EXPECT_FALSE(settings.GetPinnedZone(kRun).IsValid()) << "a Hand Sculpt pin outlived the change to Paint";

    settings.SetPaintLayer(2);
    settings.PinZone(dirt, kRun);
    settings.SetPaintLayer(2);
    EXPECT_EQ(settings.GetPinnedZone(kRun), dirt);
    settings.SetPaintLayer(0);
    EXPECT_FALSE(settings.GetPinnedZone(kRun).IsValid()) << "a Hand Paint (Dirt) pin outlived a change of material";

    settings.PinZone(dirt, kRun);
    settings.SetMode(TerrainBrushMode::Raise);
    EXPECT_FALSE(settings.GetPinnedZone(kRun).IsValid()) << "a Hand Paint pin outlived the change to Raise";
}
