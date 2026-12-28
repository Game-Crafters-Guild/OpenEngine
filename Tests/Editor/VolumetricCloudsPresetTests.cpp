// The clouds' presets (VolumetricCloudsPresets.h): a pick gives one sky, whatever the clouds held before it.
#include "Components/Rendering/PostProcessEffects/VolumetricClouds.h"
#include "Components/Rendering/PostProcessEffects/VolumetricCloudsPresets.h"
#include "RegisteredFields.h"

#include <gtest/gtest.h>

#include <string>

using namespace GameEngine;
using Components::ApplyVolumetricCloudsPreset;
using Components::VolumetricClouds;
using Components::VolumetricCloudsPreset;
using RegisteredFieldTests::ExpectEveryRegisteredFieldEquals;

namespace
{
constexpr VolumetricCloudsPreset kSkies[] = {
    VolumetricCloudsPreset::FairWeatherCumulus, VolumetricCloudsPreset::Altocumulus,
    VolumetricCloudsPreset::StratusOvercast,    VolumetricCloudsPreset::Thunderhead,
    VolumetricCloudsPreset::CirrusVeil,         VolumetricCloudsPreset::BrokenCeiling,
    VolumetricCloudsPreset::CumulusField,
};
} // namespace

TEST(VolumetricCloudsPresets, APickAfterAnotherIsTheSkyOfAFreshPick)
{
    for (const VolumetricCloudsPreset first : kSkies)
    {
        for (const VolumetricCloudsPreset second : kSkies)
        {
            SCOPED_TRACE("preset " + std::to_string(static_cast<int>(second)) + " after " +
                         std::to_string(static_cast<int>(first)));
            VolumetricClouds fresh{};
            ApplyVolumetricCloudsPreset(fresh, second);
            VolumetricClouds clouds{};
            ApplyVolumetricCloudsPreset(clouds, first);
            ApplyVolumetricCloudsPreset(clouds, second);
            ExpectEveryRegisteredFieldEquals(clouds, fresh);
        }
    }
}

TEST(VolumetricCloudsPresets, APickKeepsWhatNamesNoSky)
{
    VolumetricClouds clouds{};
    clouds.Enabled = false;
    clouds.CastShadows = true;
    clouds.ShadowStrength = 0.5f;
    clouds.ShadowDistance = 2000.0f;
    clouds.TimeScale = 0.25f;
    clouds.ShapeOffset[1] = 3.0f;
    clouds.DetailOffset[2] = 4.0f;
    VolumetricClouds wanted = clouds;
    ApplyVolumetricCloudsPreset(clouds, VolumetricCloudsPreset::FairWeatherCumulus);
    ExpectEveryRegisteredFieldEquals(clouds, wanted);
}

TEST(VolumetricCloudsPresets, CustomChangesTheNameAlone)
{
    VolumetricClouds clouds{};
    ApplyVolumetricCloudsPreset(clouds, VolumetricCloudsPreset::Thunderhead);
    VolumetricClouds wanted = clouds;
    wanted.Preset = VolumetricCloudsPreset::Custom;
    ApplyVolumetricCloudsPreset(clouds, VolumetricCloudsPreset::Custom);
    ExpectEveryRegisteredFieldEquals(clouds, wanted);
}
