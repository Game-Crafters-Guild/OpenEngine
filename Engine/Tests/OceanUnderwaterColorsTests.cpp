// The colors and the fog of the water that each view gets from OceanSurface: a submerged view takes the
// underwater set while UnderwaterColors is on, and every other view the set that is seen from above.
#include "Components/Rendering/Ocean.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/RenderServices.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/Systems/OceanExtractionSystem.h"
#include "OceanUnderwaterParams.h"

#include <gtest/gtest.h>

#include <cmath>

namespace GameEngine::Ocean
{
namespace
{
constexpr Rendering::ViewId kAbove = 3;
constexpr Rendering::ViewId kUnder = 4;
constexpr Rendering::ViewId kJustAbove = 5;

Components::OceanSurface SeaOfTwoColors(bool underwaterColors)
{
    Components::OceanSurface surface{};
    surface.DeepColor = {0.01f, 0.25f, 0.28f, 1.0f};
    surface.SubSurfaceShallowCol = {0.4f, 0.7f, 0.6f, 1.0f};
    surface.DepthFogDensity = {0.42f, 0.1f, 0.11f, 1.0f};
    surface.DepthFogStartDistance = 0.5f;
    surface.UnderwaterColors = underwaterColors;
    surface.UnderwaterDeepColor = {0.0125f, 0.5f, 0.875f, 1.0f};
    surface.UnderwaterShallowColor = {0.25f, 0.75f, 0.625f, 1.0f};
    surface.UnderwaterColorIntensity = 64.0f;
    surface.UnderwaterFogDensity = {0.06f, 0.025f, 0.02f, 1.0f};
    surface.UnderwaterFogStartDistance = 4.0f;
    return surface;
}

// Extracts the sea and gives three views their water: one high above the surface, one under it, and one
// a meter above it, where the underwater overlay is already active for the waves that cross the lens.
struct ThreeViews
{
    explicit ThreeViews(const Components::OceanSurface& surface)
    {
        ECS::World world;
        world.AddComponentImmediate(world.CreateEntity(), surface);
        Engine::Renderer::RenderServices services;
        OceanExtractionSystem system(&services);
        system.Update(world, 1.0f / 60.0f);
        OceanRenderFeature* feature = services.GetFeature<OceanRenderFeature>();
        EXPECT_NE(feature, nullptr);
        if (!feature)
            return;
        feature->SetUnderwaterActive(kAbove, false, -20.0f);
        feature->SetUnderwaterActive(kUnder, true, 2.0f);
        feature->SetUnderwaterActive(kJustAbove, true, -1.0f);
        Above = feature->GetParamsForView(kAbove);
        Under = feature->GetParamsForView(kUnder);
        JustAbove = feature->GetParamsForView(kJustAbove);
        PassJustAbove = feature->GetUnderwaterPassParamsForView(kJustAbove);
        PassUnder = feature->GetUnderwaterPassParamsForView(kUnder);
    }

    OceanParamsGPU Above;
    OceanParamsGPU Under;
    OceanParamsGPU JustAbove;
    OceanParamsGPU PassJustAbove;
    OceanParamsGPU PassUnder;
};

void ExpectColor(const ColorLinear& actual, const ColorLinear& expected)
{
    EXPECT_EQ(actual.r, expected.r);
    EXPECT_EQ(actual.g, expected.g);
    EXPECT_EQ(actual.b, expected.b);
}

void ExpectWater(const OceanParamsGPU& water, const ColorLinear& deep, const ColorLinear& shallow,
                 const ColorLinear& fog, float fogStart)
{
    ExpectColor(water.DeepColor, deep);
    ExpectColor(water.SubSurfaceShallowCol, shallow);
    EXPECT_EQ(water.DepthFogDensity.x, fog.r);
    EXPECT_EQ(water.DepthFogDensity.y, fog.g);
    EXPECT_EQ(water.DepthFogDensity.z, fog.b);
    EXPECT_EQ(water.DepthFogStartDistance, fogStart);
}

void ExpectTheSurfaces(const OceanParamsGPU& water, const Components::OceanSurface& sea)
{
    ExpectWater(water, sea.DeepColor, sea.SubSurfaceShallowCol, sea.DepthFogDensity, sea.DepthFogStartDistance);
}

// The underwater colors times their intensity (the test's values multiply with no rounding).
void ExpectTheUnderwaterSet(const OceanParamsGPU& water, const Components::OceanSurface& sea)
{
    const float scale = sea.UnderwaterColorIntensity;
    const ColorLinear deep = {sea.UnderwaterDeepColor.r * scale, sea.UnderwaterDeepColor.g * scale,
                              sea.UnderwaterDeepColor.b * scale, 1.0f};
    const ColorLinear shallow = {sea.UnderwaterShallowColor.r * scale, sea.UnderwaterShallowColor.g * scale,
                                 sea.UnderwaterShallowColor.b * scale, 1.0f};
    ExpectWater(water, deep, shallow, sea.UnderwaterFogDensity, sea.UnderwaterFogStartDistance);
}
} // namespace

// The surface is shaded by the sky's light, the underwater pass by its colors alone: one set cannot serve both.
TEST(OceanUnderwaterColors, TheSurfaceKeepsItsOwnColorsInEveryView)
{
    const Components::OceanSurface sea = SeaOfTwoColors(true);
    const ThreeViews views(sea);
    ExpectTheSurfaces(views.Above, sea);
    ExpectTheSurfaces(views.Under, sea);
    EXPECT_NE(views.JustAbove.Underwater, 0u);
    ExpectTheSurfaces(views.JustAbove, sea);
}

// What the underwater pass shades is seen through water, also below a waterline that crosses the lens.
TEST(OceanUnderwaterColors, TheUnderwaterPassTakesTheUnderwaterSetWhereverTheCameraIs)
{
    const Components::OceanSurface sea = SeaOfTwoColors(true);
    const ThreeViews views(sea);
    ExpectTheUnderwaterSet(views.PassJustAbove, sea);
    ExpectTheUnderwaterSet(views.PassUnder, sea);
}

TEST(OceanUnderwaterColors, TheIntensityScalesTheTwoColorsAndNotTheFog)
{
    Components::OceanSurface sea = SeaOfTwoColors(true);
    sea.UnderwaterColorIntensity = 2.0f;
    const ThreeViews views(sea);
    EXPECT_EQ(views.PassUnder.DeepColor.g, 1.0f);
    EXPECT_EQ(views.PassUnder.SubSurfaceShallowCol.r, 0.5f);
    EXPECT_EQ(views.PassUnder.DepthFogDensity.x, sea.UnderwaterFogDensity.r);
    sea.UnderwaterColorIntensity = -3.0f;
    EXPECT_EQ(ThreeViews(sea).PassUnder.DeepColor.g, 0.0f) << "an intensity under zero is none";
}

TEST(OceanUnderwaterColors, OffTheyChangeNoView)
{
    const Components::OceanSurface sea = SeaOfTwoColors(false);
    const ThreeViews views(sea);
    ExpectTheSurfaces(views.Above, sea);
    ExpectTheSurfaces(views.Under, sea);
    ExpectTheSurfaces(views.JustAbove, sea);
    ExpectTheSurfaces(views.PassJustAbove, sea);
    ExpectTheSurfaces(views.PassUnder, sea);
}

// A pixel with nothing behind it is fogged over FogDensity.w meters: over that way no channel lets the sky through,
// for the open sea and for the clearer water of a body in it.
TEST(OceanUnderwaterFog, NoChannelLetsTheSkyThroughWhereNothingLiesBehindTheWater)
{
    OceanParamsGPU params{};
    params.DepthFogDensity = {0.2f, 0.032f, 0.015f};
    params.DepthFogStartDistance = 2.5f;
    const auto reachOf = [&params](const OceanUnderwaterPortalData* portals) {
        OceanUnderwaterParamsGPU pass{};
        FillUnderwaterParams(pass, params, 1.0f, Mathematics::Matrix4x4{}, Mathematics::Matrix4x4{},
                             Mathematics::Vector3{}, false, OceanUnderwaterSettings{}, 0u, nullptr, portals);
        return pass.FogDensity[3];
    };
    constexpr float kLeastByte = 1.0f / 255.0f;
    const float reach = reachOf(nullptr) - params.DepthFogStartDistance;
    for (const float density : {0.2f, 0.032f, 0.015f})
        EXPECT_LT(std::exp(-density * reach), kLeastByte) << "density " << density << ", " << reach << " m";

    OceanUnderwaterPortalData portals;
    portals.Materials.emplace_back().Fog = {0.3f, 0.02f, 0.004f, 0.0f};
    const float localReach = reachOf(&portals) - params.DepthFogStartDistance;
    EXPECT_LT(std::exp(-0.004f * localReach), kLeastByte) << localReach << " m";

    params.DepthFogEndDistance = 60.0f; // an authored end stands
    EXPECT_FLOAT_EQ(reachOf(nullptr), 60.0f);
}

} // namespace GameEngine::Ocean
