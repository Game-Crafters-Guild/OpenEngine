#include "Ocean/OceanPlanarReflection.h"

#include <gtest/gtest.h>

using namespace GameEngine;
using Rendering::MaterialKeyword;

// The mirror draws with the light and the height fog of the view it reflects, and without the cluster cull,
// the cascades and the per-view effects that its own view does not run.
TEST(OceanPlanarReflectionKeywordsTest, TheMirrorKeepsTheDeclaringLightAndFogAndDropsForwardPlusAndShadows)
{
    const MaterialKeyword declaring = MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows |
                                      MaterialKeyword::Instanced | MaterialKeyword::IBL | MaterialKeyword::GTAO |
                                      MaterialKeyword::SkyLightSphere | MaterialKeyword::ScreenSpaceShadows;
    EXPECT_EQ(Ocean::PlanarReflectionWorldPassKeywords(declaring, MaterialKeyword::HeightFog),
              MaterialKeyword::Instanced | MaterialKeyword::IBL | MaterialKeyword::SkyLightSphere |
                  MaterialKeyword::HeightFog);
}
