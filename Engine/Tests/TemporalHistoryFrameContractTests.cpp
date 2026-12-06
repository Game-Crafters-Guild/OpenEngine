// The history passes rebuild and reproject points relative to the render origin (ge_invViewRel, ge_cameraPosRel,
// ge_prevViewProjRel): 300 km out a full-world point has 15.6 mm of fp32 rounding. Reads the repository source
// (GE_RENDERER_REPO_ROOT), because a shader-only edit does not restage a copy.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>

namespace
{

constexpr const char* kHistoryShaders[] = {
    "Engine/Modules/Rendering/Shaders/AmbientOcclusion/gtao_temporal.comp",
    "Engine/Modules/Rendering/Shaders/ScreenSpaceReflections/sssr_reproject.comp",
    "Engine/Modules/Rendering/Shaders/ScreenSpaceReflections/sssr_reprojection.glsl",
    "Engine/Modules/Rendering/Shaders/ddgi_glossy_resolve.comp",
    "Engine/Modules/Rendering/Shaders/ddgi_glossy_resolve_blur.comp",
    "Engine/Modules/VolumetricClouds/Shaders/volumetric_clouds_resolve.frag",
};

std::string ReadRepositoryFile(const char* repoRelative)
{
#ifndef GE_RENDERER_REPO_ROOT
    (void)repoRelative;
    return {};
#else
    std::ifstream stream(std::filesystem::path(GE_RENDERER_REPO_ROOT) / repoRelative, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
#endif
}

} // namespace

TEST(TemporalHistoryFrameContract, EveryHistoryPassReprojectsThroughTheRelativePreviousViewProjection)
{
    const std::regex fullWorldPrevious(R"(\bge_prevViewProj\b)");
    for (const char* shader : kHistoryShaders)
    {
        const std::string source = ReadRepositoryFile(shader);
        ASSERT_FALSE(source.empty()) << "cannot read " << shader;
        EXPECT_FALSE(std::regex_search(source, fullWorldPrevious)) << shader << " reads ge_prevViewProj";
        EXPECT_NE(source.find("ge_prevViewProjRel"), std::string::npos) << shader << " does not read ge_prevViewProjRel";
    }
}
