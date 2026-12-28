// A Wind Volume's seed must reach every moving noise sample, including
// crosswind deflection and the flutter phase.

// Two independent instruments, because they fail in different directions:
//   * WindSeedOffset EXECUTES the shipped expression, lifted verbatim out of the shader at build
//     time (ExtractShaderBlock.cmake). It is what pins seed 0 as the identity — the claim that
//     unseeded content is bit-unchanged by the seeding fix.
//   * GrassWindSeedWiring SCANS the shader for the call sites. Execution of one function cannot
//     see whether the OTHER three fields call it, and that omission was the whole defect.

#include <gtest/gtest.h>

#include "GlslShim.h"

#include <cctype>
#include <cmath>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{
using GameEngine::GlslShim::vec2;

namespace Shader
{
using GameEngine::GlslShim::vec2;
#include "GrassWindSeedOffsetExtracted.h"
} // namespace Shader

// The sources of the wind path: the wind field include and the wind kernel that includes it.
std::string ReadWindPathRaw()
{
    std::string sources;
    for (const char* name : {"grass_wind.glsl", "terrain_grass_wind.comp"})
    {
        const std::string path = std::string(TERRAIN_GRASS_SHADER_SOURCE_DIR) + "/" + name;
        std::ifstream in(path, std::ios::binary);
        EXPECT_TRUE(in.good()) << "could not open " << path;
        sources.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        sources.push_back('\n');
    }
    return sources;
}

// Line and block comments removed, so a call site that only APPEARS in prose cannot satisfy an
// assertion about the code. Mirrors the stripper GrassPlacementModelTests uses.
std::string StripComments(const std::string& src)
{
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size();)
    {
        if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/')
        {
            while (i < src.size() && src[i] != '\n')
                ++i;
        }
        else if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*')
        {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/'))
                ++i;
            i = i + 2 < src.size() ? i + 2 : src.size();
        }
        else
        {
            out += src[i];
            ++i;
        }
    }
    return out;
}

// Every occurrence of `callee(`, brace-matched so a nested call comes back whole, split into the
// function's own DEFINITION and its CALL sites. The split matters: a definition's parameter list
// mentions none of the arguments a call passes, so folding the two together would make an
// "every site passes the seed" assertion fail on the definition and pass on nothing.
struct CalleeSites
{
    std::vector<std::string> CallArgs;
    size_t Definitions = 0;
};

CalleeSites FindSites(const std::string& src, const std::string& callee)
{
    CalleeSites sites;
    const std::string needle = callee + "(";
    size_t at = 0;
    while ((at = src.find(needle, at)) != std::string::npos)
    {
        // Reject an identifier that merely ENDS with the callee's name (snoise vs mysnoise).
        const bool boundedLeft = at == 0 || (!std::isalnum(static_cast<unsigned char>(src[at - 1])) &&
                                             src[at - 1] != '_');
        size_t i = at + needle.size();
        int depth = 1;
        const size_t start = i;
        for (; i < src.size() && depth > 0; ++i)
        {
            if (src[i] == '(')
                ++depth;
            else if (src[i] == ')')
                --depth;
        }
        if (boundedLeft && depth == 0)
        {
            // A definition's parameter list is followed by its body; a call is followed by an
            // operator, a separator or a terminator. Nothing else in GLSL puts `{` there.
            size_t after = i;
            while (after < src.size() && std::isspace(static_cast<unsigned char>(src[after])))
                ++after;
            if (after < src.size() && src[after] == '{')
                ++sites.Definitions;
            else
                sites.CallArgs.push_back(src.substr(start, i - 1 - start));
        }
        at = at + needle.size();
    }
    return sites;
}

bool Mentions(const std::string& text, const char* needle)
{
    return text.find(needle) != std::string::npos;
}

// Collapse whitespace so an argument spanning a wrapped line compares as one token run.
std::string Squash(const std::string& text)
{
    std::string out;
    bool pendingSpace = false;
    for (char c : text)
    {
        if (std::isspace(static_cast<unsigned char>(c)))
        {
            pendingSpace = !out.empty();
            continue;
        }
        if (pendingSpace)
            out += ' ';
        pendingSpace = false;
        out += c;
    }
    return out;
}

} // namespace

// Seed 0 is the identity. This is the whole basis for "content that never authored a seed is
// bit-unchanged by the fix" — and it is a claim about the SHIPPED expression, so it is executed
// rather than restated. NOTE that the component's default is 3.0f, not 0 (TerrainGrass.h), so the
// unchanged set is content authored to exactly 0, not content that left the field alone.
TEST(WindSeedOffset, SeedZeroIsTheIdentityOffset)
{
    const vec2 offset = Shader::WindGustSeedOffset(0.0f);
    EXPECT_FLOAT_EQ(offset.x, 0.0f);
    EXPECT_FLOAT_EQ(offset.y, 0.0f);
}

// Two different authored seeds have to land the noise in genuinely different places. Simplex noise
// has unit-scale features, so an offset that differed by a fraction of a unit would leave two
// terrains visibly correlated even though the arithmetic "used" the seed.
TEST(WindSeedOffset, DistinctSeedsSeparateTheFieldByManyNoiseFeatures)
{
    const vec2 a = Shader::WindGustSeedOffset(1.0f);
    const vec2 b = Shader::WindGustSeedOffset(2.0f);
    const vec2 delta = b - a;
    const float distance = std::sqrt(delta.x * delta.x + delta.y * delta.y);
    // One unit of authored seed must move the sample point by many noise features. 8 is a floor
    // chosen well below the shipped separation (~36), not a restatement of it.
    EXPECT_GT(distance, 8.0f) << "adjacent seeds sample nearly the same noise";
}

// The two axes must not move together, or the offset walks a single diagonal line through the
// noise and two seeds an integer apart can alias onto similar structure.
TEST(WindSeedOffset, TheTwoAxesMoveInOppositeDirections)
{
    const vec2 offset = Shader::WindGustSeedOffset(1.0f);
    EXPECT_GT(offset.x, 0.0f);
    EXPECT_LT(offset.y, 0.0f);
}

TEST(GrassWindSeedWiring, VolumeGustAndDetailShareASeedAndTravel)
{
    const std::string src = StripComments(ReadWindPathRaw());
    const auto gust = FindSites(src, "WindGustStrengthAndDetail");
    ASSERT_EQ(gust.CallArgs.size(), 1u);
    EXPECT_TRUE(Mentions(gust.CallArgs.front(), "seed"));
    EXPECT_TRUE(Mentions(gust.CallArgs.front(), "travel"));
    const auto local = FindSites(src, "WindGustStrength");
    ASSERT_EQ(local.CallArgs.size(), 1u);
    EXPECT_TRUE(Mentions(local.CallArgs.front(), "Mode.w"));
    EXPECT_TRUE(Mentions(local.CallArgs.front(), "Mode.yz"));
}

TEST(GrassWindSeedWiring, EveryGrassNoiseSiteIsOffsetByTheSeed)
{
    const std::string src = StripComments(ReadWindPathRaw());

    // Positive controls: a scanner that read the wrong file, or matched nothing, would satisfy
    // every loop below vacuously.
    ASSERT_GT(src.size(), 200u) << "the wind path read back empty or stripped to nothing";
    // The shared gust function covers the broad and detail octaves. The other samples
    // supply crosswind deflection and the flutter phase.
    const CalleeSites noise = FindSites(src, "WindSimplexNoise2D");
    ASSERT_EQ(noise.CallArgs.size(), 2u);
    for (const std::string& arg : noise.CallArgs)
        EXPECT_TRUE(Mentions(arg, "WindGustSeedOffset")) << "unseeded sample at " << Squash(arg);
}

// The deflection is the site the defect lived at, and it feeds BOTH the animated wind direction and
// the static resting lean. Pin its seed by name rather than only by the aggregate count above, so a
// future edit that seeds some other site instead cannot keep the totals looking right.
TEST(GrassWindSeedWiring, TheCrossWindDeflectionTakesTheSeedFromItsCaller)
{
    const std::string src = StripComments(ReadWindPathRaw());

    const CalleeSites deflect = FindSites(src, "windDeflectedDir");
    ASSERT_EQ(deflect.Definitions, 1u)
        << "expected windDeflectedDir to be defined exactly once in this file";
    // The still pose has no volume. A volume supplies the seed for both its
    // resting direction and its moving direction.
    ASSERT_EQ(deflect.CallArgs.size(), 3u);
    EXPECT_TRUE(Mentions(deflect.CallArgs[1], "seed"));
    EXPECT_TRUE(Mentions(deflect.CallArgs[2], "seed"));
    const auto weather = FindSites(src, "GrassWeatherResponse");
    ASSERT_EQ(weather.CallArgs.size(), 2u);
    EXPECT_TRUE(Mentions(weather.CallArgs.front(), "Seed"));
    EXPECT_TRUE(Mentions(weather.CallArgs.back(), "Mode.w"));
}
