// No-sky ambient-floor contract on ibl.glsl: the engine forces Env.iblIntensity
// to 0 whenever no environment source has active content (RenderServicesWorldPass,
// IBLGenNode, the ocean and grass contributors), so a GE_EvaluateIBL-tail multiply
// by Env.iblIntensity silently kills the authored AmbientLight floor in exactly the
// no-sky scenes it exists for. The intensity therefore lives INSIDE the environment
// samplers — only env-sourced radiance scales — and the floor is added after
// sampling. This test pins that shape of the shader source so a refactor cannot
// silently re-couple the floor to the sky's intensity slider.
//
// Reads the repo shader source via GE_RENDERER_REPO_ROOT (dev-only anchor, same
// precedent as RenderPipelineCompilerTests' rendergraph fleet gate): a staged copy
// only refreshes when its staging target rebuilds, which a shader-only edit does
// not trigger — the source file is the artifact under test and is never stale.

#include <gtest/gtest.h>

#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Mathematics/CubeFaces.h"
#include "Rendering/Sky/SkyIrradianceTable.h"
#include "Types/ParseNumber.h"
#include "../Source/Engine/Rendering/EnvironmentCubeFaces.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace
{

std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open())
        return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Strip //-comments so prose mentioning Env.iblIntensity never counts as a use.
std::string StripLineComments(const std::string& source)
{
    std::string out;
    out.reserve(source.size());
    std::size_t pos = 0;
    while (pos < source.size())
    {
        const std::size_t comment = source.find("//", pos);
        const std::size_t lineEnd = source.find('\n', pos);
        if (comment == std::string::npos || (lineEnd != std::string::npos && comment > lineEnd))
        {
            if (lineEnd == std::string::npos)
            {
                out.append(source, pos, std::string::npos);
                break;
            }
            out.append(source, pos, lineEnd + 1 - pos);
            pos = lineEnd + 1;
            continue;
        }
        out.append(source, pos, comment - pos);
        if (lineEnd == std::string::npos)
            break;
        out.push_back('\n');
        pos = lineEnd + 1;
    }
    return out;
}

// Function body = from the signature to the first '}' at column 0 (house shader style).
std::string ExtractFunctionBody(const std::string& source, const std::string& signature)
{
    const std::size_t begin = source.find(signature);
    if (begin == std::string::npos)
        return {};
    const std::size_t end = source.find("\n}", begin);
    if (end == std::string::npos)
        return {};
    return source.substr(begin, end + 2 - begin);
}

std::size_t CountOccurrences(const std::string& haystack, const std::string& needle)
{
    std::size_t count = 0;
    for (std::size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size()))
        ++count;
    return count;
}

// Lets a test pin a composed EXPRESSION without pinning its formatting.
std::string StripWhitespace(const std::string& source)
{
    std::string out;
    out.reserve(source.size());
    for (const char c : source)
        if (!std::isspace(static_cast<unsigned char>(c)))
            out.push_back(c);
    return out;
}

std::string LoadShaderWithoutComments(const char* relativePath)
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path =
        std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Modules/Rendering/Shaders" / relativePath;
    return StripLineComments(ReadTextFile(path));
#endif
}

// ibl.glsl and the sky-light include it takes its environment reads from.
std::string LoadIblGlslWithoutComments()
{
    return LoadShaderWithoutComments("Includes/ibl.glsl") + LoadShaderWithoutComments("Includes/sky_light.glsl");
}

// The value text of a `#define name value` line, or empty.
std::string_view DefinedText(const std::string& source, const std::string& name)
{
    const std::string key = "#define " + name + " ";
    const std::size_t at = source.find(key);
    if (at == std::string::npos)
        return {};
    const std::string_view rest = std::string_view(source).substr(at + key.size());
    return rest.substr(0, rest.find_first_of(" \t\r\n"));
}

// The integer a `#define name value` line gives, or -1.
int DefinedInteger(const std::string& source, const std::string& name)
{
    return static_cast<int>(GameEngine::ParseInt(DefinedText(source, name)).value_or(-1));
}

// The float a `#define name value` line gives, or nullopt.
std::optional<float> DefinedFloat(const std::string& source, const std::string& name)
{
    return GameEngine::ParseFloat(DefinedText(source, name));
}

// The std140 offset of `memberName` in a block whose members are floats, vec4s and vec4 arrays (the
// environment block's member kinds), or the block's size when `memberName` is empty; -1 when a member of
// another kind is found or the member is not there.
int Std140Offset(const std::string& source, const std::string& blockName, const std::string& memberName)
{
    const std::size_t open = source.find('{', source.find(blockName));
    const std::size_t close = source.find('}', open);
    if (open == std::string::npos || close == std::string::npos)
        return -1;
    std::istringstream members(source.substr(open + 1, close - open - 1));
    int offset = 0;
    std::string type;
    while (members >> type)
    {
        std::string declarator;
        members >> declarator;
        const std::size_t bracket = declarator.find('[');
        const std::string name = declarator.substr(0, std::min(bracket, declarator.find(';')));
        if (!memberName.empty() && name == memberName)
            return type == "float" ? offset : (offset + 15) / 16 * 16;
        int count = 1;
        if (bracket != std::string::npos)
        {
            const std::string extent = declarator.substr(bracket + 1, declarator.find(']') - bracket - 1);
            count = std::isdigit(static_cast<unsigned char>(extent[0]))
                        ? static_cast<int>(GameEngine::ParseInt(extent).value_or(-1))
                        : DefinedInteger(source, extent);
        }
        if (type == "float" && bracket == std::string::npos)
            offset += 4;
        else if (type == "vec4")
            offset = (offset + 15) / 16 * 16 + 16 * count;
        else
            return -1;
    }
    return memberName.empty() ? (offset + 15) / 16 * 16 : -1;
}

int Std140BlockBytes(const std::string& source, const std::string& blockName)
{
    return Std140Offset(source, blockName, {});
}

// `source` as a variant compiles it: each `#if defined(<name>)` region up to its `#endif` kept without the
// two lines when `defined`, else dropped. The regions hold no #else and no nested condition.
std::string WithDefine(std::string source, const std::string& name, bool defined)
{
    const std::string open = "#if defined(" + name + ")";
    const std::string close = "#endif";
    for (std::size_t at = source.find(open); at != std::string::npos; at = source.find(open, at))
    {
        const std::size_t end = source.find(close, at);
        if (end == std::string::npos)
            return {};
        if (defined)
        {
            source.erase(end, close.size());
            source.erase(at, open.size());
        }
        else
            source.erase(at, end + close.size() - at);
    }
    return source;
}

// The environment block as a variant declares it. `byHeight` stands for GE_SKY_LIGHT_BY_HEIGHT, which
// env_data_ubo.glsl defines for SkyLightFlatHeight or SkyLightSphere; `sphere` for GE_SKY_LIGHT_SPHERE.
std::string EnvironmentBlockVariant(const std::string& block, bool byHeight, bool sphere)
{
    return WithDefine(WithDefine(block, "GE_SKY_LIGHT_BY_HEIGHT", byHeight), "GE_SKY_LIGHT_SPHERE", sphere);
}

} // namespace

// The env samplers own the intensity scale: with no active sky the engine zeroes
// Env.iblIntensity, and only these two functions may consume it.
TEST(IblShaderContract, EnvSamplersFoldIblIntensity)
{
    const std::string source = LoadIblGlslWithoutComments();
    ASSERT_FALSE(source.empty()) << "ibl.glsl not found via GE_RENDERER_REPO_ROOT";

    const std::string irradiance =
        ExtractFunctionBody(source, "vec3 GE_SampleEnvironmentIrradiance");
    ASSERT_FALSE(irradiance.empty());
    EXPECT_NE(irradiance.find("Env.iblIntensity"), std::string::npos)
        << "GE_SampleEnvironmentIrradiance must scale by Env.iblIntensity";

    const std::string prefilter =
        ExtractFunctionBody(source, "vec3 GE_SampleEnvironmentPrefilter");
    ASSERT_FALSE(prefilter.empty());
    EXPECT_NE(prefilter.find("Env.iblIntensity"), std::string::npos)
        << "GE_SampleEnvironmentPrefilter must scale by Env.iblIntensity";
}

// The cubes are on world axes and their ground lies along the bake eye's up, so the plain reads darken
// under Env.iblUp (+Y on a flat world), not under world +Y.
TEST(IblShaderContract, ThePlainReadsDarkenUnderTheBakeEyesUp)
{
    const std::string source = LoadIblGlslWithoutComments();
    ASSERT_FALSE(source.empty()) << "ibl.glsl not found via GE_RENDERER_REPO_ROOT";
    for (const char* sampler : {"vec3 GE_SampleEnvironmentIrradiance", "vec3 GE_SampleEnvironmentPrefilter"})
    {
        const std::string body = StripWhitespace(ExtractFunctionBody(source, sampler));
        ASSERT_FALSE(body.empty()) << sampler;
        EXPECT_NE(body.find("GE_EnvironmentGroundVisibility(dot(direction,Env.iblUp.xyz),groundParticipation)"),
                  std::string::npos)
            << sampler << " darkens under world +Y, not under the cubes' ground";
    }
}

// Env.iblIntensity is read only in the cube samplers and the planet's sky light readers. A tail
// multiply on the GE_EvaluateIBL returns sets the AmbientLight floor to 0 in no-sky scenes, because
// the engine sets the intensity to 0 there.
TEST(IblShaderContract, NoIblIntensityUseOutsideEnvSamplers)
{
    const std::string source = LoadIblGlslWithoutComments();
    ASSERT_FALSE(source.empty()) << "ibl.glsl not found via GE_RENDERER_REPO_ROOT";

    const std::size_t total = CountOccurrences(source, "Env.iblIntensity");
    std::size_t inSamplers = 0;
    for (const char* sampler : {"vec3 GE_SampleEnvironmentIrradiance", "vec3 GE_SampleEnvironmentPrefilter",
                                "vec3 GE_SkyLightIrradiance(", "vec3 GE_SkyLightPrefilter(", "vec3 GE_SkyLightShaped("})
        inSamplers += CountOccurrences(ExtractFunctionBody(source, sampler), "Env.iblIntensity");
    EXPECT_EQ(total, inSamplers)
        << "Env.iblIntensity referenced outside the env samplers — a tail rescale "
           "re-couples the ambient floor to the sky intensity and kills it in no-sky scenes";
}

// The floor joins the diffuse budget AFTER the (intensity-scaled) irradiance
// sample, never inside it: (irr + GE_AmbientFloor(N)) keeps the floor alive at
// iblIntensity == 0 and exactly zero without an AmbientLight component.
TEST(IblShaderContract, AmbientFloorAddedOutsideSampledIrradiance)
{
    const std::string source = LoadIblGlslWithoutComments();
    ASSERT_FALSE(source.empty()) << "ibl.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(source.find("irr + GE_AmbientFloor("), std::string::npos)
        << "diffuse budget must be (sampled irradiance + additive floor)";
}

// Material occlusion reaches indirect diffuse in EVERY variant. so.ao is the material's
// occlusion map (ORM.r); the screen-space GTAO only min()s into it (gtao_consume.glsl),
// and its keyword is set per-view only where an AO PostProcessVolume is active
// (WorldRenderNode). Branching the ambient term on GE_GTAO_ENABLED therefore discards
// occlusion maps in the default editor and every scene without an AO volume — the
// shipped regression this pins. Occlusion is an ambient-only term, so the assertion is
// deliberately about GE_EvaluateIBL and nothing in the direct lighting path.
TEST(IblShaderContract, IndirectDiffuseOcclusionIsNotGatedOnTheGtaoKeyword)
{
    const std::string source = LoadIblGlslWithoutComments();
    ASSERT_FALSE(source.empty()) << "ibl.glsl not found via GE_RENDERER_REPO_ROOT";

    EXPECT_EQ(CountOccurrences(source, "GE_GTAO_ENABLED"), 0u)
        << "ibl.glsl must not branch on the GTAO keyword: the occlusion response is "
           "variant-independent, and a #ifdef here drops material occlusion maps in "
           "every scene without an AO volume";

    const std::string body = ExtractFunctionBody(source, "vec3 GE_EvaluateIBL");
    ASSERT_FALSE(body.empty()) << "GE_EvaluateIBL not found";
    EXPECT_EQ(CountOccurrences(body, "vec3 baseAmbient ="), 1u)
        << "one unconditional baseAmbient definition — a second means a keyword branch "
           "put the occlusion term on only one side";
    EXPECT_NE(body.find("GE_GtaoMultiBounce(so.ao, so.baseColor)"), std::string::npos)
        << "indirect diffuse must carry the surface occlusion";
}

// Full visibility must be an EXACT no-op, because this term now multiplies the indirect
// diffuse of EVERY surface rather than only AO-volume views: the Jimenez fit overshoots
// 1.0 by ~1e-4 at visibility 1 for albedo above 0.8, so without the upper clamp content
// carrying no occlusion (so.ao == 1.0) would gain energy from this change.
// Pin the COMPOSED expression, not its parts: merely mentioning vec3(1.0) also matches
// max(max(vec3(visibility), fit), vec3(1.0)), which FLOORS the result at 1.0 — occlusion
// then darkens nothing and the term can only brighten. min() has to be the outer call.
// Boundary: this pins the source shape. There is no in-process GLSL evaluator here, so
// the numeric claim itself rests on the fit's closed form, not on execution.
TEST(IblShaderContract, MultiBounceCannotBrightenAtFullVisibility)
{
    const std::string source = LoadIblGlslWithoutComments();
    ASSERT_FALSE(source.empty()) << "ibl.glsl not found via GE_RENDERER_REPO_ROOT";

    const std::string body =
        StripWhitespace(ExtractFunctionBody(source, "vec3 GE_GtaoMultiBounce"));
    ASSERT_FALSE(body.empty()) << "GE_GtaoMultiBounce not found";
    EXPECT_NE(body.find("min(max(vec3(visibility),fit),vec3(1.0))"), std::string::npos)
        << "GE_GtaoMultiBounce must return min(max(vec3(visibility), fit), vec3(1.0)): a "
           "lower bound at the visibility and an UPPER bound at 1.0, so full visibility is "
           "an exact no-op and occlusion can never brighten";
}

// A surface that composes its own environment reflection into its emission (the ocean) sets
// so.environmentSpecularCoverage to the share of the pixel the standard lobe still covers. The
// coverage has to scale the WHOLE base lobe, the table's grazing bias included: so.specularWeight
// only scales F0 and leaves the bias, which is most of the reflection at grazing angles. It also
// has to scale the weight the screen-space reflections replace, or SSR would put the lobe back.
TEST(IblShaderContract, EnvironmentSpecularCoverageScalesTheWholeBaseLobe)
{
    const std::string source = LoadIblGlslWithoutComments();
    ASSERT_FALSE(source.empty()) << "ibl.glsl not found via GE_RENDERER_REPO_ROOT";

    const std::string body = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_EvaluateIBL"));
    ASSERT_FALSE(body.empty()) << "GE_EvaluateIBL not found";
    const std::size_t coverage = body.find("specularWeight*=so.environmentSpecularCoverage;");
    ASSERT_NE(coverage, std::string::npos)
        << "GE_EvaluateIBL must multiply the reconstructed lobe (F0 * scale + bias) by "
           "so.environmentSpecularCoverage";
    const std::size_t lobe = body.find("vec3specular=pref*(specularWeight+so.environmentReflectionWeight);");
    ASSERT_NE(lobe, std::string::npos);
    EXPECT_LT(coverage, lobe) << "the coverage must scale the lobe before it is formed";
    const std::size_t replaceable =
        body.find("vec3replaceableWeight=(specularWeight+so.environmentReflectionWeight)*specAO;");
    ASSERT_NE(replaceable, std::string::npos);
    EXPECT_LT(coverage, replaceable) << "the coverage must scale the weight SSR replaces";
    const std::size_t bias = body.find("vec3specularWeight=(specF0*ab.x+ab.y);");
    ASSERT_NE(bias, std::string::npos);
    EXPECT_LT(bias, coverage) << "the coverage must scale the bias term, not only F0";
}

// A surface that weights its own reflection of the environment (the ocean's Fresnel with its
// dials) publishes that weight, and the environment term evaluates the radiance for it: the same
// prefiltered sample, after the local probe's parallax, the DDGI reflection composite and the
// AmbientLight specular fill, so those sources reach that reflection as they reach the standard
// lobe. The reflection the surface put in its emission itself (a planar capture) is published
// too, and screen-space reflections replace all of it: the weight they replace is the sum, and
// the incident radiance is the weighted mean, so weight x incident is exactly what the forward
// pass added (pref x (standard + own weight) + the emitted reflection).
TEST(IblShaderContract, SurfaceReflectionTakesTheEnvironmentSourcesAndIsReplaceable)
{
    const std::string source = LoadIblGlslWithoutComments();
    ASSERT_FALSE(source.empty()) << "ibl.glsl not found via GE_RENDERER_REPO_ROOT";

    const std::string body = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_EvaluateIBL"));
    ASSERT_FALSE(body.empty()) << "GE_EvaluateIBL not found";
    const std::size_t lobe = body.find("vec3specular=pref*(specularWeight+so.environmentReflectionWeight);");
    EXPECT_NE(lobe, std::string::npos)
        << "the surface's own reflection weight must multiply the same environment radiance as the "
           "standard lobe";
    const std::size_t ddgi = body.find("pref=GE_DDGICompositeReflection(");
    const std::size_t parallax = body.find("vec3prefDir=GE_LocalReflectionDirection(positionRel,skyR);");
    ASSERT_NE(parallax, std::string::npos);
    if (lobe != std::string::npos)
    {
        EXPECT_LT(parallax, lobe);
        if (ddgi != std::string::npos)
        {
            EXPECT_LT(ddgi, lobe) << "the DDGI composite must reach the surface's own reflection";
        }
    }
    EXPECT_NE(body.find("vec3replaceableWeight=(specularWeight+so.environmentReflectionWeight)*specAO;"),
              std::string::npos)
        << "screen-space reflections must replace the surface's own reflection with the standard lobe";
    EXPECT_NE(body.find("ge_sssrSpecularWeight=replaceableWeight+vec3(so.emittedReflection.a);"),
              std::string::npos)
        << "the reflection the surface emitted itself must be replaceable too";
    EXPECT_NE(body.find("ge_sssrIncidentRadiance=pref+(so.emittedReflection.rgb-pref*so.emittedReflection.a)/"
                        "max(ge_sssrSpecularWeight,vec3(1e-6));"),
              std::string::npos)
        << "the incident radiance must be the weighted mean, so weight x incident is what was added";
}

// The environment block has one declaration, env_data_ubo.glsl; its std140 size is the C++ block's,
// and its irradiance table holds the C++ table's entries, heights and cells.
TEST(IblShaderContract, TheEnvironmentBlockHasOneDeclarationThatMatchesTheCppBlock)
{
    const std::string block = LoadShaderWithoutComments("Includes/env_data_ubo.glsl");
    ASSERT_FALSE(block.empty()) << "Includes/env_data_ubo.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(StripWhitespace(block).find("#include\"sky_irradiance_table_layout.glsl\""), std::string::npos);
    EXPECT_EQ(block.find("skyLightEye"), std::string::npos) << "the cubes are on world axes: the block holds no eye frame";
    const std::string layout = LoadShaderWithoutComments("Includes/sky_irradiance_table_layout.glsl");
    ASSERT_FALSE(layout.empty()) << "Includes/sky_irradiance_table_layout.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(StripWhitespace(block).find(
                  "#ifdefined(GE_SKY_LIGHT_FLAT_HEIGHT)||defined(GE_SKY_LIGHT_SPHERE)#defineGE_SKY_LIGHT_BY_HEIGHT#endif"),
              std::string::npos);
    const std::string sphereBlock = EnvironmentBlockVariant(layout + block, true, true);
    EXPECT_EQ(Std140BlockBytes(sphereBlock, "uniform EnvDataUBO"),
              static_cast<int>(GameEngine::Engine::Renderer::ImageBasedLightingFeature::kEnvDataBytes));
    // ImageBasedLightingFeature.cpp static_asserts the same offsets on EnvDataGpu.
    const std::pair<const char*, int> offsets[] = {
        {"iblUp", 240}, {"skyLightPlanet", 256}, {"skyLightColumn", 320}, {"skyLightIrradiance", 448}};
    for (const auto& [member, offset] : offsets)
        EXPECT_EQ(Std140Offset(sphereBlock, "uniform EnvDataUBO", member), offset) << member;
    // A flat planet's variant by height declares the block up to the table, its last member; a variant
    // without a sky light keyword declares it up to the sky light fields, the block of a world without them.
    EXPECT_EQ(Std140BlockBytes(EnvironmentBlockVariant(layout + block, true, false), "uniform EnvDataUBO"), 448);
    EXPECT_EQ(Std140BlockBytes(EnvironmentBlockVariant(layout + block, false, false), "uniform EnvDataUBO"), 256);
    EXPECT_EQ(DefinedInteger(layout, "GE_SKY_IRRADIANCE_TABLE_ENTRIES"),
              static_cast<int>(GameEngine::Rendering::kSkyIrradianceTableEntries));
    EXPECT_EQ(DefinedInteger(layout, "GE_SKY_IRRADIANCE_TABLE_HEIGHTS"),
              static_cast<int>(GameEngine::Rendering::kSkyIrradianceTableHeights));
    EXPECT_EQ(DefinedInteger(layout, "GE_SKY_IRRADIANCE_TABLE_CELLS"),
              static_cast<int>(GameEngine::Rendering::kSkyIrradianceTableCells));
    for (const char* reader : {"Includes/ibl.glsl", "Ocean/ocean_spray_gpu_sim.comp"})
    {
        const std::string source = LoadShaderWithoutComments(reader);
        ASSERT_FALSE(source.empty()) << reader;
        EXPECT_EQ(source.find("EnvDataUBO"), std::string::npos) << reader << " declares its own environment block";
        EXPECT_NE(source.find("env_data_ubo.glsl\""), std::string::npos) << reader << " must include env_data_ubo.glsl";
    }
}

// With no planet the cubes are read as they are. A sphere's point reads them turned onto the bake eye's up,
// darkened under its own horizon, times its table term over the bake eye's term from the CPU's column; a flat
// planet reads the column alone (CPU mirrors: SkyAtmosphereLutReferenceTests).
TEST(IblShaderContract, TheSkyLightReadsTheCubesInThePointsFrameAndTakesTheTablesMagnitude)
{
    const std::string source = LoadIblGlslWithoutComments();
    const std::string at = StripWhitespace(ExtractFunctionBody(source, "GE_SkyLight GE_SkyLightAt("));
    ASSERT_FALSE(at.empty()) << "GE_SkyLightAt not found in ibl.glsl";
    EXPECT_NE(at.find("if(!light.planet)returnlight;"), std::string::npos);
    EXPECT_NE(at.find("vec3cubeUp=GE_TAP_LOD0(ge_irradianceCube,Env.skyLightFrame.xyz).rgb;"
                      "light.flatSky=dot(cubeUp,kSkyLightLuminance)<Env.skyLightSun.w;"),
              std::string::npos)
        << "the cubes' sky is night when their read at the eye's up is under the floor";
    // The bake eye's term reads the column (the table at the eye's sun cosine) as the point's term reads the table.
    EXPECT_NE(at.find("if(!light.planet)returnlight;light.bakeGround=Env.skyLightColumn[0].rgb;light.bakeTarget="
                      "GE_SkyLightColumnAt((Env.skyLightFlatPlanet.z-GE_SKY_IRRADIANCE_TABLE_LIFT)/Env.skyLightFrame.w);"),
              std::string::npos);
    EXPECT_EQ(at.find("cubeUpInverse"), std::string::npos) << "a point's term is taken over the cubes' own read";
    EXPECT_EQ(at.find("GE_SkyEyeFrame"), std::string::npos) << "the eye's frame is built per pixel";
    EXPECT_NE(at.find("light.turnAxis=cross(up,Env.skyLightFrame.xyz);light.turnCosine=dot(up,Env.skyLightFrame.xyz);"),
              std::string::npos);
    EXPECT_EQ(at.find("abs(up."), std::string::npos) << "the point's frame branches on a world axis";
    const std::string toCube = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_SkyLightToCube("));
    EXPECT_NE(toCube.find("{returnGE_SkyLightTurn(directionWS,light.turnAxis,light.turnCosine);}"), std::string::npos)
        << "the cubes are on world axes: a direction turns from the point's up to the eye's, and that is all";
    // A flat planet keeps the world's frame and its one sun angle: it reads the column, never a table row.
    EXPECT_NE(at.find("light.flatPlanet=Env.skyLightFlatPlanet.x>0.0;"), std::string::npos);
    const std::size_t flatOpen = at.find("if(light.flatPlanet)#endif{");
    const std::size_t flatClose = at.find("returnlight;}", flatOpen);
    ASSERT_NE(flatOpen, std::string::npos) << "GE_SkyLightAt has no flat planet branch";
    ASSERT_NE(flatClose, std::string::npos);
    const std::string flat = at.substr(flatOpen, flatClose - flatOpen);
    EXPECT_NE(flat.find("floatheightShare=(positionWS.y-Env.skyLightFlatPlanet.y-GE_SKY_IRRADIANCE_TABLE_LIFT)/"
                        "Env.skyLightFrame.w;"),
              std::string::npos);
    EXPECT_NE(flat.find("light.groundTarget=light.bakeGround;"), std::string::npos);
    EXPECT_NE(flat.find("light.heightTarget=GE_SkyLightColumnAt(heightShare);"), std::string::npos);
    EXPECT_EQ(flat.find("GE_SkyLightTableRow"), std::string::npos) << "a flat planet reads a table row per pixel";
    const std::string column = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_SkyLightColumnAt("));
    EXPECT_NE(column.find("returnmix(Env.skyLightColumn[row].rgb,Env.skyLightColumn[row+1].rgb,fraction);"),
              std::string::npos);
    // A sphere's point reads each table row between the same two sun entries, at the same weight.
    const std::string entries = StripWhitespace(ExtractFunctionBody(source, "void GE_SkyLightSunEntries("));
    EXPECT_NE(entries.find("floats=sign(sunCos)*sqrt(abs(sunCos));constintkLast=GE_SKY_IRRADIANCE_TABLE_ENTRIES-1;"
                           "floatposition=clamp((s+kFloorRoot)/(1.0+kFloorRoot),0.0,1.0)*float(kLast);"
                           "lower=min(int(position),kLast-1);weight=position-float(lower);"),
              std::string::npos);
    const std::string tableRow = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_SkyLightTableRow("));
    EXPECT_NE(tableRow.find("intcell=row*GE_SKY_IRRADIANCE_TABLE_ENTRIES+lower;returnmix(Env.skyLightIrradiance[cell].rgb,"
                            "Env.skyLightIrradiance[cell+1].rgb,weight);"),
              std::string::npos);
    // A sphere's point takes its own sun angle and its height over the surface: one reciprocal square root
    // for its up and its distance, the sun's entries once, and the ground row once.
    EXPECT_NE(at.find("floatsquaredRadius=dot(fromCenter,fromCenter);floatinverseRadius=inversesqrt(squaredRadius);"
                      "vec3up=fromCenter*inverseRadius;"),
              std::string::npos);
    EXPECT_EQ(at.find("length("), std::string::npos) << "a second square root of the point's distance";
    EXPECT_NE(at.find("GE_SkyLightSunEntries(dot(up,Env.skyLightSun.xyz),entry,entryWeight);"), std::string::npos);
    EXPECT_EQ(CountOccurrences(at, "GE_SkyLightSunEntries("), 1u) << "the sun's entries are computed per row";
    EXPECT_NE(at.find("floatheightShare=(squaredRadius*inverseRadius-Env.skyLightPlanet.w-GE_SKY_IRRADIANCE_TABLE_LIFT)/"
                      "Env.skyLightFrame.w;"),
              std::string::npos);
    EXPECT_NE(at.find("light.groundTarget=GE_SkyLightTableRow(0,entry,entryWeight);vec3lowerRow=light.groundTarget;"
                      "if(row>0)lowerRow=GE_SkyLightTableRow(row,entry,entryWeight);light.heightTarget=mix(lowerRow,"
                      "GE_SkyLightTableRow(row+1,entry,entryWeight),fraction);"),
              std::string::npos)
        << "a point under the first height row reads the ground row again";
    const std::string target = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_SkyLightTarget("));
    EXPECT_NE(target.find("returnlight.groundTarget+(light.heightTarget-light.groundTarget)*upShare;"),
              std::string::npos)
        << "the blend must keep the ground row exact where both rows are equal";
    const std::string bakeTarget = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_SkyLightBakeTarget("));
    EXPECT_NE(bakeTarget.find("returnlight.bakeGround+(light.bakeTarget-light.bakeGround)*upShare;"), std::string::npos)
        << "the bake eye's term blends as the point's term blends";
    const std::string upShare = StripWhitespace(ExtractFunctionBody(source, "float GE_SkyLightUpShare("));
    EXPECT_NE(upShare.find("return0.5+0.5*dot(normalize(directionWS),light.up);"), std::string::npos);
    for (const char* reader : {"vec3 GE_SkyLightIrradiance(", "vec3 GE_SkyLightPrefilter("})
    {
        const std::string body = StripWhitespace(ExtractFunctionBody(source, reader));
        ASSERT_FALSE(body.empty()) << reader << " not found in ibl.glsl";
        EXPECT_NE(body.find("if(!light.planet)returnGE_SampleEnvironment"), std::string::npos) << reader;
        const bool liftedOnAFlatPlanet =
            body.find("if(light.flatPlanet)returnGE_SkyLightLifted(light,directionWS,GE_SampleEnvironmentIrradiance("
                      "directionWS,groundParticipation));") != std::string::npos ||
            body.find("if(light.flatPlanet)returnGE_SkyLightLifted(light,directionWS,GE_SampleEnvironmentPrefilter("
                      "directionWS,lod,groundParticipation));") != std::string::npos;
        EXPECT_TRUE(liftedOnAFlatPlanet)
            << reader << ": a flat planet reads the cubes in the world's frame and lifts them by its height";
        EXPECT_NE(body.find("if(light.flatSky){planetLight=GE_SkyLightTarget(light,GE_SkyLightUpShare(light,directionWS))*"
                            "Env.iblIntensity;}"),
                  std::string::npos)
            << reader;
        // The view hands over from the plain light to the planet light by its share; at a share of 1 the plain read
        // is skipped, at 0 the read is the plain light.
        const bool handsOver =
            body.find("floatshare=GE_SkyLightViewShare();if(share<1.0)planetLight=mix(GE_SampleEnvironmentIrradiance("
                      "directionWS,groundParticipation),planetLight,share);returnplanetLight;") != std::string::npos ||
            body.find("floatshare=GE_SkyLightViewShare();if(share<1.0)planetLight=mix(GE_SampleEnvironmentPrefilter("
                      "directionWS,lod,groundParticipation),planetLight,share);returnplanetLight;") != std::string::npos;
        EXPECT_TRUE(handsOver) << reader << ": the view's share does not mix the plain light into the planet light";
        EXPECT_NE(body.find("vec3direction=normalize(directionWS);"), std::string::npos) << reader;
        EXPECT_TRUE(body.find("ge_irradianceCube,GE_SkyLightToCube(light,direction))") != std::string::npos ||
                    body.find("ge_prefilterCube,GE_SkyLightToCube(light,direction),lod)") != std::string::npos)
            << reader << ": a sphere's point reads the cube in the turned direction";
        EXPECT_NE(body.find("*GE_EnvironmentGroundVisibility(dot(direction,light.up),groundParticipation)*Env.iblIntensity;"),
                  std::string::npos)
            << reader << ": a sphere's point darkens the cube read under its own horizon, not under world +Y";
        EXPECT_NE(body.find("planetLight=GE_SkyLightShaped(light,directionWS,cubeRead);"), std::string::npos) << reader;
    }
    // The share is the per-view block's where the full block is in scope, else 1 (the planet light).
    const std::string viewShare = StripWhitespace(ExtractFunctionBody(source, "float GE_SkyLightViewShare("));
    EXPECT_NE(viewShare.find("#ifdefined(GE_VIEW_PARAMS_DECLARED)&&!defined(GE_VIEWPARAMS_CORE_ONLY)&&"
                             "!defined(GE_VIEWPARAMS_OMIT_PROJ)returnge_skyLight.x;#elsereturn1.0;#endif"),
              std::string::npos)
        << viewShare;
    // A scaled read is the cube read times the point's term over the bake eye's term, bounded by kSkyLightShapeMax
    // times the point's own term. The night floor bounds the bake eye's term by its luminance, one factor for all
    // three channels.
    EXPECT_EQ(CountOccurrences(StripWhitespace(source), "constvec3kSkyLightLuminance=vec3(0.2126,0.7152,0.0722);"), 1u);
    std::ostringstream bound;
    bound << "constfloatkSkyLightShapeMax=" << std::fixed << std::setprecision(1) << GameEngine::Rendering::kSkyLightShapeMax << ";";
    EXPECT_EQ(CountOccurrences(StripWhitespace(source), bound.str()), 1u) << "expected " << bound.str() << " once";
    const std::string shaped = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_SkyLightShaped("));
    ASSERT_FALSE(shaped.empty()) << "GE_SkyLightShaped not found in ibl.glsl";
    EXPECT_NE(shaped.find("floatupShare=GE_SkyLightUpShare(light,directionWS);vec3target=GE_SkyLightTarget(light,upShare);"
                          "vec3bake=GE_SkyLightBakeTarget(light,upShare);"
                          "floatfloorShare=min(dot(bake,kSkyLightLuminance)/Env.skyLightSun.w,1.0);"
                          "returnmin(cubeRead*(target/max(bake,vec3(kSkyLightTermMin)))*floorShare,"
                          "target*(kSkyLightShapeMax*Env.iblIntensity));"),
              std::string::npos);
    // A flat planet's read adds the table's share from the cubes' bake height to the point's: 0 at the
    // bake height, so the cubes bit for bit. Both terms read the column by the same function.
    const std::string lifted = StripWhitespace(ExtractFunctionBody(source, "vec3 GE_SkyLightLifted("));
    ASSERT_FALSE(lifted.empty()) << "GE_SkyLightLifted not found in ibl.glsl";
    EXPECT_NE(lifted.find("floatupShare=GE_SkyLightUpShare(light,directionWS);vec3bake=GE_SkyLightBakeTarget(light,upShare);"
                          "floatfloorShare=min(dot(bake,kSkyLightLuminance)/Env.skyLightSun.w,1.0);"
                          "vec3share=(GE_SkyLightTarget(light,upShare)-bake)/max(bake,vec3(kSkyLightTermMin))*floorShare;"),
              std::string::npos);
    EXPECT_NE(lifted.find("returncubeRead+cubeRead*min(share,vec3(kSkyLightShapeMax-1.0));"), std::string::npos);
    // A material variant compiles one kind of planet. The spray is one program for every world, so it
    // defines both keywords and selects the kind at run time.
    const std::string spray = StripWhitespace(LoadShaderWithoutComments("Ocean/ocean_spray_gpu_sim.comp"));
    EXPECT_NE(spray.find("#defineGE_SKY_LIGHT_SPHERE#defineGE_SKY_LIGHT_FLAT_HEIGHT#include"), std::string::npos)
        << "the spray must read the sky light of a flat planet and of a sphere";
}

// The table's bake and its reader take the row count, the bake's lift and the sun cosine axis from one
// include. The sky view and the capture build the eye's frame by one function, GE_SkyEyeFrame; its CPU
// reference for the tests is SkyEyeFrameReference.h.
TEST(IblShaderContract, TheTableBakeAndItsReaderShareTheRowsTheLiftTheSunAxisAndTheEyeFrame)
{
    const std::string layoutSource = LoadShaderWithoutComments("Includes/sky_irradiance_table_layout.glsl");
    ASSERT_FALSE(layoutSource.empty()) << "Includes/sky_irradiance_table_layout.glsl not found via GE_RENDERER_REPO_ROOT";
    const std::string layout = StripWhitespace(layoutSource);
    EXPECT_NE(layout.find("#defineGE_SKY_IRRADIANCE_TABLE_LIFT1.0"), std::string::npos);
    EXPECT_EQ(DefinedFloat(layoutSource, "GE_SKY_IRRADIANCE_TABLE_SUN_COSINE_FLOOR_ROOT"),
              GameEngine::Rendering::kSkyIrradianceSunCosineFloorRoot);
    const std::string bake = StripWhitespace(LoadShaderWithoutComments("sky_irradiance_table.comp"));
    ASSERT_FALSE(bake.empty()) << "sky_irradiance_table.comp not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(bake.find("#include\"Includes/sky_irradiance_table_layout.glsl\""), std::string::npos);
    EXPECT_NE(bake.find("floateyeRadius=(uAtmos.planetRadius+GE_SKY_IRRADIANCE_TABLE_LIFT)+height;"), std::string::npos);
    EXPECT_NE(bake.find("float(GE_SKY_IRRADIANCE_TABLE_HEIGHTS-1u)"), std::string::npos);
    const std::string ibl = StripWhitespace(LoadIblGlslWithoutComments());
    EXPECT_NE(bake.find("mix(-GE_SKY_IRRADIANCE_TABLE_SUN_COSINE_FLOOR_ROOT,1.0,"), std::string::npos);
    EXPECT_NE(ibl.find("constfloatkFloorRoot=GE_SKY_IRRADIANCE_TABLE_SUN_COSINE_FLOOR_ROOT;"), std::string::npos);
    for (const char* literal : {"kGroundLift", "kHeightRows", "kBakeLift", "0.58480234"})
    {
        EXPECT_EQ(bake.find(literal), std::string::npos) << "sky_irradiance_table.comp holds its own " << literal;
        EXPECT_EQ(ibl.find(literal), std::string::npos) << "ibl.glsl holds its own " << literal;
    }

    const std::string frame = StripWhitespace(
        ExtractFunctionBody(LoadShaderWithoutComments("Includes/sky_eye_frame.glsl"), "void GE_SkyEyeFrame("));
    ASSERT_FALSE(frame.empty()) << "GE_SkyEyeFrame not found in Includes/sky_eye_frame.glsl";
    EXPECT_NE(frame.find("vec3northRef=abs(up.z)>0.98?vec3(1.0,0.0,0.0):vec3(0.0,0.0,1.0);east=normalize(cross(up,"
                         "northRef));north=normalize(cross(east,up));"),
              std::string::npos);
    const std::string lut = StripWhitespace(LoadShaderWithoutComments("sky_view_lut.comp"));
    ASSERT_FALSE(lut.empty()) << "sky_view_lut.comp not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(lut.find("#include\"Includes/sky_eye_frame.glsl\""), std::string::npos);
    EXPECT_NE(lut.find("GE_SkyEyeFrame(up,east,north);"), std::string::npos);
    EXPECT_EQ(ibl.find("GE_SkyEyeFrame("), std::string::npos) << "the sky light builds the eye's frame per pixel";
    // The capture bakes the cubes on world axes: it reads the LUT on the frame of the bake eye's up from its block.
    const std::string capture = StripWhitespace(LoadShaderWithoutComments("sky_capture_cube.frag"));
    ASSERT_FALSE(capture.empty()) << "sky_capture_cube.frag not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(capture.find("#include\"Includes/sky_eye_frame.glsl\""), std::string::npos);
    EXPECT_NE(capture.find("vec3bakeEyeUp=normalize(uSky.bakeEyeUpWS);vec3east;vec3north;GE_SkyEyeFrame(bakeEyeUp,east,north);"
                           "vec3dLocal=vec3(dot(dirWS,east),dot(dirWS,bakeEyeUp),dot(dirWS,north));"),
              std::string::npos)
        << "the capture reads the sky on the bake eye's frame";
    EXPECT_NE(capture.find("vec3sunLocal=vec3(dot(sunWS,east),dot(sunWS,bakeEyeUp),dot(sunWS,north));"), std::string::npos)
        << "the capture's ground is lit for the world sun as the bake eye sees it";
    // A sky fixed to the world is baked by the world direction, as sky_render.frag draws it.
    EXPECT_NE(capture.find("GradientSkyColor(dirWS)"), std::string::npos) << "the gradient is baked turned";
    EXPECT_NE(capture.find("EncodeDirToLatLongUv(RotateAroundY(dirWS,uSky.moonUboPad1))"), std::string::npos)
        << "the skybox is baked turned";
    for (const std::string* reader : {&lut, &ibl, &capture})
        EXPECT_EQ(reader->find("northRef"), std::string::npos) << "a second copy of the eye frame's rule";
}

// Every read of the irradiance cube outside the sky-light functions skips the point's own sky light.
// The water body and the spray take GE_SkyLightIrradiance; the raw readers that stay are the IBL and
// sky-light includes, the cube's capture, and DDGI and the volumetric fog's light (issue #7082).
TEST(IblShaderContract, TheWaterBodyAndTheSprayTakeTheSkyLightTerm)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT is not defined: the shader sources are not reachable";
#else
    const std::filesystem::path modules = std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Modules";
    const std::regex rawRead(R"((texture|textureLod|GE_TAP_LOD0)\s*\(\s*\w*[iI]rradianceCube\b)");
    std::size_t scanned = 0;
    for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(modules))
    {
        const std::filesystem::path& path = entry.path();
        const std::string extension = path.extension().string();
        if (!entry.is_regular_file() || (extension != ".glsl" && extension != ".comp" && extension != ".frag" &&
                                         extension != ".vert"))
            continue;
        const std::string generic = path.generic_string();
        if (generic.find("/Shaders/") == std::string::npos)
            continue;
        ++scanned;
        const std::string name = path.filename().string();
        if (name == "ibl.glsl" || name == "sky_light.glsl" || name == "volumetric_fog_light.comp" ||
            name.rfind("ddgi", 0) == 0 || name.rfind("sky_capture", 0) == 0)
            continue;
        const std::string source = StripLineComments(ReadTextFile(path));
        EXPECT_FALSE(std::regex_search(source, rawRead))
            << generic << " reads the irradiance cube without the point's sky light: call GE_SkyLightIrradiance";
    }
    EXPECT_GT(scanned, 100u) << "the scan found too few shaders under " << modules.generic_string();
#endif
}

// Every source of the water shading (the sea and a water mesh) takes the point's sky light through
// WaterShade's one ambient read, at the shaded point. The sea reads no sky light of its own.
TEST(IblShaderContract, TheWaterShadingTakesTheSkyLightAtTheShadedPoint)
{
    const std::string shading = StripWhitespace(LoadShaderWithoutComments("Water/water_shading.glsl"));
    ASSERT_FALSE(shading.empty()) << "Water/water_shading.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(shading.find("returnWaterBlendIblAmbient(fallbackAmbient,GE_SkyLightIrradiance(GE_SkyLightAt(positionWS),"
                           "normalDir,0.0),Env.iblUp.w);"),
              std::string::npos)
        << "the water's ambient must read the sky light at its point";
    EXPECT_NE(shading.find("vec3skyAmbient=WaterApplyIblAmbient(inputs.FallbackAmbient,sIn.positionWS,NmacroTop);"),
              std::string::npos)
        << "the water body";
    EXPECT_NE(shading.find("WaterApplyIblAmbient(vec3(0.12),sIn.positionWS,NmacroTop)"), std::string::npos)
        << "the submerged bubbles";
    const std::string sea = LoadShaderWithoutComments("Ocean/ocean_surface.glsl");
    ASSERT_FALSE(sea.empty());
    EXPECT_EQ(sea.find("GE_SkyLight"), std::string::npos) << "a second sky light read in the sea's source";
    // GE_SkyLightIrradiance applies the IBL intensity, so the blend takes the irradiance as it is, by a share that
    // says only whether an environment source has content.
    const std::string optics = StripWhitespace(LoadShaderWithoutComments("Water/water_optics.glsl"));
    ASSERT_FALSE(optics.empty()) << "Water/water_optics.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(optics.find("returnmix(fallbackAmbient,scaledIrradiance,environmentShare);"),
              std::string::npos)
        << "the water's ambient must apply the IBL intensity once";
    const std::string spray = StripWhitespace(LoadShaderWithoutComments("Ocean/ocean_spray_gpu_sim.comp"));
    ASSERT_FALSE(spray.empty()) << "Ocean/ocean_spray_gpu_sim.comp not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(spray.find("ambient=WaterBlendIblAmbient(ambient,GE_SkyLightIrradiance(GE_SkyLightAt(world),"
                         "vec3(0.0,1.0,0.0),0.0),Env.iblUp.w);"),
              std::string::npos)
        << "the spray's ambient must apply the IBL intensity once";
}

// The cubes are on world axes, so the volumetric fog's far term (the composite's and the forward passes')
// reads its sky and ground along the bake eye's up from the fog's block, never along a fixed axis. The
// fog's lighting pass reads the same up (VolumetricFogGpu.IndirectLightReadsTheIrradianceCubeAlongTheBakeEyesUp).
TEST(IblShaderContract, TheFogsFarTermReadsTheIrradianceCubeAlongTheBakeEyesUp)
{
    const std::string farTerm = StripWhitespace(LoadShaderWithoutComments("Includes/volumetric_fog_far.glsl"));
    ASSERT_FALSE(farTerm.empty()) << "Includes/volumetric_fog_far.glsl not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(farTerm.find("vec3skyIrr=GE_VOLUMETRIC_FOG_IRRADIANCE_TAP(GE_VOLUMETRIC_FOG_IRRADIANCE,GE_VOLUMETRIC_FOG.uIblUp.xyz)"
                           ".rgb;"),
              std::string::npos);
    EXPECT_NE(farTerm.find("vec3groundIrr=GE_VOLUMETRIC_FOG_IRRADIANCE_TAP(GE_VOLUMETRIC_FOG_IRRADIANCE,-GE_VOLUMETRIC_FOG."
                           "uIblUp.xyz).rgb;"),
              std::string::npos);
    EXPECT_EQ(farTerm.find("GE_VOLUMETRIC_FOG_IRRADIANCE,vec3("), std::string::npos) << "a read along a fixed axis";
    const std::string fields = StripWhitespace(LoadShaderWithoutComments("Includes/volumetric_fog_params_fields.glsl"));
    EXPECT_NE(fields.find("vec4uIblUp;"), std::string::npos);
}

// The sky capture and a probe's face camera take kEnvironmentCubeFaces: the ray Right * (2s - 1) + Up * (1 - 2t)
// + Forward of texel (s, t) is read back by a cube map lookup at the same face and (s, t), so the cubes are on
// world axes. Checked at the centers of a 4 x 4 grid of each face.
TEST(IblShaderContract, TheEnvironmentCubeFacesWriteTheTexelsTheirDirectionsLookUp)
{
    using GameEngine::Engine::Renderer::kEnvironmentCubeFaces;
    constexpr int kGrid = 4;
    for (uint32_t face = 0; face < kEnvironmentCubeFaces.size(); ++face)
    {
        const auto& basis = kEnvironmentCubeFaces[face];
        for (int row = 0; row < kGrid; ++row)
        {
            for (int column = 0; column < kGrid; ++column)
            {
                const float texelS = (static_cast<float>(column) + 0.5f) / kGrid;
                const float texelT = (static_cast<float>(row) + 0.5f) / kGrid;
                const GameEngine::Mathematics::Vector3 ray =
                    basis.Right * (2.0f * texelS - 1.0f) + basis.Up * (1.0f - 2.0f * texelT) + basis.Forward;
                const auto lookup = GameEngine::Mathematics::CubeMapCoordinateOf(ray);
                SCOPED_TRACE(::testing::Message() << "face " << face << " texel (" << texelS << ", " << texelT << ")");
                EXPECT_EQ(lookup.Face, face);
                EXPECT_NEAR(lookup.S, texelS, 1.0e-5f);
                EXPECT_NEAR(lookup.T, texelT, 1.0e-5f);
            }
        }
    }
}
