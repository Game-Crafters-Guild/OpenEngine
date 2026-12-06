#include <gtest/gtest.h>

#include "Rendering/Core/Device.h" // ShaderSourceKind
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <string>

using namespace GameEngine::Rendering;

// The ocean loads every program by name from a cooked package first; a program
// with no package can only compile from source, which no shipped runtime does.
TEST(OceanShaderPackages, EveryRequestedOceanProgramIsCooked)
{
    const char* programs[] = {"ocean_shadow_sim",          "ocean_spline_raster_depth", "ocean_spline_raster_flow",
                              "ocean_spline_raster_clip",  "ocean_spline_raster_albedo", "ocean_spray_sim",
                              "ocean_spray_cull",          "ocean_spray_draw"};
    for (const char* program : programs)
    {
        ShaderPackage package{};
        std::string error;
        EXPECT_TRUE(LoadShaderPkg(std::string("Shaders/") + program + ".shaderpkg", ShaderSourceKind::SpirV,
                                  package, &error))
            << program << ": " << error;
        EXPECT_FALSE(package.stageBytes.empty()) << program;
    }
}
