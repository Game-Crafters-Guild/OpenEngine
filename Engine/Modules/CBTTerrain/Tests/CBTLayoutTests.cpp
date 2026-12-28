// Static layout contract: the CBTLayout.h constants/struct sizes that must stay
// lockstep with cbt_layout.glsl. Most are enforced by static_assert at compile
// time; these runtime checks make the contract visible as test cases and guard
// the u32 sum-tree derivation for the default 128k pool.

#include <gtest/gtest.h>

#include "CBTTerrain/CBTDeepDecode.h"    // kDeepDecodeSubdiv (S2a GLSL mirror lock)
#include "CBTTerrain/CBTDemandTuning.h"  // kOffFrustumKeepOcc (pressure recover mark)
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTPoolCensus.h"
#include "CBTTerrain/CBTPoolHealth.h"    // kCBTSaturatedOccupancy (pressure full mark)
#include "CBTTerrain/CBTSphereRoots.h"
#include "Mathematics/WorldPosition.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "Terrain/TerrainTypes.h" // TerrainGPUParams — the C++ twin of TerrainParamsEntry

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine::CBTTerrain;
// TerrainMaterialRecord + the terrain material defaults live in the Terrain module — the one both
// the CBT surface and the grass shaders read the table from.
using namespace GameEngine::Terrain;

// --- Minimal GLSL struct parser + std430 layout calculator -------------------------------------
// Presence checks ("the field is still spelled somewhere in the file") cannot see a reorder, an
// insert, or a scalar -> vecN change — each of which silently corrupts every GPU read of the
// mirror struct. These helpers parse the GLSL declarations in order and compute their std430
// offsets so the lock can compare them against offsetof() on the C++ twin. Only what the mirror
// structs actually use is supported (scalars, vecN, arrays, nested structs); anything else fails
// the test loudly rather than passing silently.
namespace
{

struct GlslField
{
    std::string Type;
    std::string Name;
    bool IsArray = false;
    uint32_t ArrayLen = 1;
};

struct Std430Layout
{
    uint32_t Size = 0;
    uint32_t Align = 0;
    std::vector<uint32_t> Offsets; // parallel to the field list it was computed from
};

std::string SlurpFile(const std::string& path)
{
    std::ifstream f(path);
    if (!f.is_open())
        return {};
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Drop `// ...` line comments so struct bodies parse as plain declarations.
std::string StripLineComments(const std::string& src)
{
    std::string out;
    out.reserve(src.size());
    size_t i = 0;
    while (i <= src.size())
    {
        const size_t nl = src.find('\n', i);
        const size_t end = (nl == std::string::npos) ? src.size() : nl;
        const size_t slashes = src.find("//", i);
        const size_t cut = (slashes != std::string::npos && slashes < end) ? slashes : end;
        out.append(src, i, cut - i);
        out.push_back('\n');
        if (nl == std::string::npos)
            break;
        i = nl + 1;
    }
    return out;
}

// Body of `struct <name> { ... }`, braces balanced.
bool ExtractStructBody(const std::string& src, const std::string& structName, std::string& outBody)
{
    std::smatch m;
    if (!std::regex_search(src, m, std::regex("struct\\s+" + structName + "\\s*\\{")))
        return false;
    size_t i = static_cast<size_t>(m.position(0)) + static_cast<size_t>(m.length(0)); // past '{'
    const size_t start = i;
    int depth = 1;
    for (; i < src.size() && depth > 0; ++i)
    {
        if (src[i] == '{')
            ++depth;
        else if (src[i] == '}')
            --depth;
    }
    if (depth != 0)
        return false;
    outBody = src.substr(start, i - 1 - start);
    return true;
}

// Field declarations in DECLARATION ORDER. `constants` resolves symbolic array lengths.
bool ParseGlslStructFields(const std::string& strippedSrc, const std::string& structName,
                           const std::map<std::string, uint32_t>& constants,
                           std::vector<GlslField>& out, std::string& outError)
{
    out.clear();
    std::string body;
    if (!ExtractStructBody(strippedSrc, structName, body))
    {
        outError = "struct " + structName + " not found";
        return false;
    }
    const std::regex declRe(
        R"(^\s*([A-Za-z_][A-Za-z0-9_]*)\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[\s*([A-Za-z0-9_]+)\s*\])?\s*$)");
    size_t start = 0;
    while (true)
    {
        const size_t semi = body.find(';', start);
        if (semi == std::string::npos)
            break;
        const std::string decl = body.substr(start, semi - start);
        start = semi + 1;
        if (decl.find_first_not_of(" \t\r\n") == std::string::npos)
            continue;
        std::smatch m;
        if (!std::regex_match(decl, m, declRe))
        {
            outError = structName + ": unparsed declaration '" + decl + "'";
            return false;
        }
        GlslField f;
        f.Type = m[1].str();
        f.Name = m[2].str();
        if (m[3].matched)
        {
            f.IsArray = true;
            const std::string len = m[3].str();
            if (!len.empty() && std::isdigit(static_cast<unsigned char>(len[0])) != 0)
            {
                f.ArrayLen = static_cast<uint32_t>(std::stoul(len));
            }
            else
            {
                const auto it = constants.find(len);
                if (it == constants.end())
                {
                    outError = structName + ": unknown array length '" + len + "'";
                    return false;
                }
                f.ArrayLen = it->second;
            }
        }
        out.push_back(std::move(f));
    }
    if (out.empty())
        outError = structName + ": no field declarations parsed";
    return !out.empty();
}

bool Std430ScalarOrVector(const std::string& type, uint32_t& size, uint32_t& align)
{
    if (type == "float" || type == "uint" || type == "int" || type == "bool")
    { size = 4; align = 4; return true; }
    if (type == "vec2" || type == "uvec2" || type == "ivec2") { size = 8; align = 8; return true; }
    if (type == "vec3" || type == "uvec3" || type == "ivec3") { size = 12; align = 16; return true; }
    if (type == "vec4" || type == "uvec4" || type == "ivec4") { size = 16; align = 16; return true; }
    return false;
}

uint32_t RoundUp(uint32_t v, uint32_t a) { return (v + a - 1u) / a * a; }

// std430: member offsets round up to the member's alignment; an ARRAY's stride is the element
// size rounded to the element alignment (no vec4 round-up — that is std140); the struct's own
// alignment is the max member alignment and its size rounds up to that.
bool ComputeStd430(const std::vector<GlslField>& fields,
                   const std::map<std::string, Std430Layout>& knownStructs, Std430Layout& out,
                   std::string& outError)
{
    out = {};
    uint32_t cursor = 0;
    uint32_t structAlign = 1;
    for (const GlslField& f : fields)
    {
        uint32_t size = 0;
        uint32_t align = 0;
        if (!Std430ScalarOrVector(f.Type, size, align))
        {
            const auto it = knownStructs.find(f.Type);
            if (it == knownStructs.end())
            {
                outError = "unknown member type '" + f.Type + "' (member " + f.Name + ")";
                return false;
            }
            size = it->second.Size;
            align = it->second.Align;
        }
        const uint32_t offset = RoundUp(cursor, align);
        out.Offsets.push_back(offset);
        cursor = offset + (f.IsArray ? RoundUp(size, align) * f.ArrayLen : size);
        structAlign = std::max(structAlign, align);
    }
    out.Align = structAlign;
    out.Size = RoundUp(cursor, structAlign);
    return true;
}

// One expected field of a C++ mirror struct: the GLSL spelling it must carry, and the byte
// offset offsetof() reports on the C++ side.
struct ExpectedField
{
    const char* Name;
    const char* GlslType;
    uint32_t ArrayLen;
    size_t Offset;
};

// One shader file that re-declares a shared std430 struct against the buffer it rides on.
struct MirrorSource
{
    std::string Label;
    std::string Path;
};

#if defined(CBT_SHADER_SOURCE_DIR) && defined(TERRAIN_GRASS_SHADER_SOURCE_DIR) && \
    defined(RENDERING_SHADER_INCLUDES_DIR)
// The guarded set. TerrainParamsEntryMirrorSetIsComplete rediscovers the real set from the tree and
// fails if this list has fallen behind, so adding a fifth mirror cannot go unnoticed.
std::vector<MirrorSource> TerrainParamsMirrorSources()
{
    const std::string cbt = CBT_SHADER_SOURCE_DIR;
    const std::string grass = TERRAIN_GRASS_SHADER_SOURCE_DIR;
    return {
        {"cbt_terrain_params.glsl", cbt + "/cbt_terrain_params.glsl"},
        {"terrain_grass_surface.glsl", grass + "/terrain_grass_surface.glsl"},
        {"terrain_grass_vertex_modifier.glsl", grass + "/terrain_grass_vertex_modifier.glsl"},
        {"terrain_grass_place.comp", grass + "/terrain_grass_place.comp"},
        {"terrain_grass_plan.comp", grass + "/terrain_grass_plan.comp"},
        {"terrain_grass_classify.comp", grass + "/terrain_grass_classify.comp"},
        {"terrain_grass_wind.comp", grass + "/terrain_grass_wind.comp"},
    };
}

// The material record is mirrored against the same table for the same reason, and it is now
// declared ONCE: both terrain surfaces include Includes/terrain_material_albedo.glsl, which carries
// the record and the albedo resolve run on it. The drift lock stays regardless — the mirror is
// against the C++ TerrainMaterialRecord, and one GLSL copy can drift from C++ just as two could —
// and the completeness sweep below is what makes "declared once" a checked fact rather than a
// claim: a file that re-declares the struct fails it.
std::vector<MirrorSource> TerrainMaterialRecordMirrorSources()
{
    const std::string includes = RENDERING_SHADER_INCLUDES_DIR;
    return {
        {"terrain_material_albedo.glsl", includes + "/terrain_material_albedo.glsl"},
    };
}

// The two surfaces that SHADE a terrain. A different set from the mirror list above, and kept
// separate on purpose: "where the record is declared" collapsed to one file when the albedo resolve
// was shared, while "who reads a material" is still two, and the locks below are about the readers.
// Folding them into one list is what makes a lock quietly stop checking one of its two subjects.
std::vector<MirrorSource> TerrainMaterialSurfaces()
{
    const std::string cbt = CBT_SHADER_SOURCE_DIR;
    const std::string grass = TERRAIN_GRASS_SHADER_SOURCE_DIR;
    return {
        {"cbt_surface.glsl", cbt + "/cbt_surface.glsl"},
        {"terrain_grass_surface.glsl", grass + "/terrain_grass_surface.glsl"},
    };
}
#endif

#if defined(GE_ENGINE_MODULES_DIR)
// Every shader under Engine/Modules that declares `struct <name> {`, by filename. The rediscovery
// half of a drift lock: a hand-written mirror list is exactly the thing that goes quietly stale.
std::vector<std::string> DiscoverGlslStructDeclarations(const std::string& structName)
{
    std::vector<std::string> discovered;
    const std::filesystem::path root{GE_ENGINE_MODULES_DIR};
    if (!std::filesystem::is_directory(root))
        return discovered;

    const std::regex declPattern{"struct\\s+" + structName + "\\s*\\{"};
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
    {
        if (!entry.is_regular_file())
            continue;
        const std::string ext = entry.path().extension().string();
        if (ext != ".glsl" && ext != ".comp" && ext != ".vert" && ext != ".frag")
            continue;
        const std::string src = StripLineComments(SlurpFile(entry.path().string()));
        if (std::regex_search(src, declPattern))
            discovered.push_back(entry.path().filename().string());
    }
    std::sort(discovered.begin(), discovered.end());
    return discovered;
}

std::vector<std::string> MirrorLabels(const std::vector<MirrorSource>& sources)
{
    std::vector<std::string> labels;
    for (const auto& source : sources)
        labels.push_back(source.Label);
    std::sort(labels.begin(), labels.end());
    return labels;
}
#endif

} // namespace

TEST(CBTLayout, StructSizesMatchStd430)
{
    EXPECT_EQ(sizeof(CBTNeighbors), 16u);
    EXPECT_EQ(sizeof(CBTBisectorData), 32u);
    // S2a (sector, local) storage: 4 x vec4 legacy block + 4 x uvec2 sector tail. The legacy
    // corner/meta offsets are pinned unmoved so every flag-off consumer stays byte-identical.
    EXPECT_EQ(sizeof(CBTVertexData), 96u);
    EXPECT_EQ(offsetof(CBTVertexData, Meta), 48u);
    EXPECT_EQ(offsetof(CBTVertexData, Sector0), 64u);
    EXPECT_EQ(offsetof(CBTVertexData, DeepTag), 88u);
    // The 256 B scalar block, then the page, height-chain and corner-residual vec4s, the six face dirty rects, the
    // surface extent, the cull-view table (3 mat4, 3 vec4, one uvec4), the planet center pair, the seabed ray paths,
    // the water shore and the ray drops.
    EXPECT_EQ(sizeof(CBTFrameParams), 816u); // ... + extent + 3 mat4 + 3 vec4 + uvec4 + 2 vec4 + 7 vec4
    EXPECT_EQ(offsetof(CBTFrameParams, PriorityParams), 224u); // last field before the water plane
    EXPECT_EQ(offsetof(CBTFrameParams, WaterPlane), 240u);
    EXPECT_EQ(offsetof(CBTFrameParams, PageParams), 256u); // appended after the scalar block
    EXPECT_EQ(offsetof(CBTFrameParams, HeightChain), 272u); // the draw's level rule, for the cull
    EXPECT_EQ(offsetof(CBTFrameParams, TerrainCornerResidual), 288u); // the exact planar corner
    EXPECT_EQ(offsetof(CBTFrameParams, SphereDirty), 304u);
    EXPECT_EQ(offsetof(CBTFrameParams, SurfaceExtent), 400u);
    EXPECT_EQ(offsetof(CBTFrameParams, CullViewProjRel), 416u); // std140 mat4 array stride 64
    EXPECT_EQ(offsetof(CBTFrameParams, CullViewEye), 608u);
    EXPECT_EQ(offsetof(CBTFrameParams, CullViewInfo), 656u);
    EXPECT_EQ(offsetof(CBTFrameParams, PlanetCenter), 672u);
    EXPECT_EQ(offsetof(CBTFrameParams, PlanetCenterResidual), 688u);
    EXPECT_EQ(offsetof(CBTFrameParams, SeabedCover), 704u);
    EXPECT_EQ(offsetof(CBTFrameParams, SeabedRefractionReach), 768u);
    EXPECT_EQ(offsetof(CBTFrameParams, WaterShore), 784u);
    EXPECT_EQ(offsetof(CBTFrameParams, SeabedRayDrop), 800u); // CBTFrameSlot's last vec4
    EXPECT_EQ(offsetof(CBTBisectorData, Indices), 20u);
}

namespace
{
// True when cell (x, z) of pyramid level `level` is marked. Each level's bits follow the finer levels', row by row.
bool CellMarked(const HeightChangeCells& cells, uint32_t level, uint32_t x, uint32_t z)
{
    uint32_t bit = z * (kHeightChangeCellSide >> level) + x;
    for (uint32_t finer = 0; finer < level; ++finer)
        bit += (kHeightChangeCellSide >> finer) * (kHeightChangeCellSide >> finer);
    return ((cells.Words()[bit >> 5u] >> (bit & 31u)) & 1u) != 0u;
}
} // namespace

// A rect marks the cell that each of its edges lies on, at every pyramid level. Classify's rect test counts a box that
// only touches an edge, so CBT_HeightCellsMeet must find a marked cell for that box too.
TEST(CBTLayout, HeightChangeCellsMarkTheCellEachEdgeOfARectLiesOnAtEveryLevel)
{
    HeightChangeCells cells;
    // edges on the low sides of cells 64 and 128
    cells.Mark(GameEngine::Mathematics::Rect::FromEdges(0.25f, 0.25f, 0.5f, 0.5f));
    for (uint32_t level = 0; level < kHeightChangeLevels; ++level)
    {
        EXPECT_TRUE(CellMarked(cells, level, 64u >> level, 64u >> level)) << "low edge, level " << level;
        EXPECT_TRUE(CellMarked(cells, level, 128u >> level, 128u >> level)) << "high edge, level " << level;
    }
    EXPECT_FALSE(CellMarked(cells, 0u, 63u, 64u)) << "a cell outside the rect was marked";
    EXPECT_FALSE(CellMarked(cells, 0u, 129u, 128u)) << "a cell outside the rect was marked";
}

// A zero-area rect marks the cell under it and counts as a change, but the bounds grow only by rects with area: alone it
// re-evaluates nothing (HasArea), and beside a rect with area the bounds are that rect's.
TEST(CBTLayout, HeightChangeCellsCountAZeroAreaMarkButKeepItOutOfTheBounds)
{
    HeightChangeCells cells;
    cells.Mark(GameEngine::Mathematics::Rect{0.75f, 0.25f, 0.0f, 0.0f}); // the low corner of cell (192, 64)
    EXPECT_TRUE(cells.AnyCellMarked());
    EXPECT_FALSE(cells.HasArea());
    EXPECT_TRUE(cells.Bounds().IsEmpty());
    EXPECT_TRUE(CellMarked(cells, 0u, 192u, 64u)) << "the cell under the point";
    EXPECT_FALSE(CellMarked(cells, 0u, 191u, 64u));
    EXPECT_FALSE(CellMarked(cells, 0u, 192u, 63u));
    HeightChangeCells united;
    united.Unite(cells);
    EXPECT_TRUE(united.AnyCellMarked()) << "a zero-area change survives a union";

    const GameEngine::Mathematics::Rect area = GameEngine::Mathematics::Rect::FromEdges(0.125f, 0.125f, 0.25f, 0.25f);
    cells.Mark(area);
    EXPECT_EQ(cells.Bounds(), area) << "the zero-area rect stretched the bounds";
    EXPECT_TRUE(CellMarked(cells, 0u, 192u, 64u)) << "the cell under the point stays marked";
}

// The surface-params buffer is CBT domain state only: the material palette that used to ride in it
// now lives in the terrain material table, which both terrain surfaces and the grass read. Lock
// what remains — the planet page tail's offsets, that the struct still fits one ring slot, and the
// negative that no compiled-in palette came back. Field-by-field C++ <-> GLSL agreement is
// GlslSurfaceStructsMatchCppStd430's job.
TEST(CBTLayout, SurfaceParamsCarriesNoMaterialPalette)
{
    // No palette: the planet page tail and the planet's center follow the 96B scalar block directly.
    EXPECT_EQ(sizeof(CBTSurfaceParams), 240u);
    EXPECT_EQ(offsetof(CBTSurfaceParams, PageAnchors), 96u);
    EXPECT_EQ(offsetof(CBTSurfaceParams, PageEye), 192u);
    EXPECT_LE(sizeof(CBTSurfaceParams), kCBTSurfaceParamsSlotStride); // still fits one ring slot

#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << "cannot open " << path;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();
    EXPECT_FALSE(std::regex_search(src, std::regex(R"(vec3\s+kLayerColors\s*\[)")))
        << "cbt_surface.glsl declares a compiled-in colour palette again; materials come from the "
           "terrain material table";
    EXPECT_FALSE(std::regex_search(src, std::regex(R"(struct\s+CBTMaterialLayerData\s*\{)")))
        << "cbt_surface.glsl still declares CBTMaterialLayerData, whose C++ twin is deleted — the "
           "mirror would be locked to nothing";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// A blade's grounded base takes the terrain's albedo from the SHARED resolve, not from a second one
// of its own.
//
// This is a drift lock on a defect that shipped. The grass surface used to carry its own
// sampleTerrainMaterialColor: it read the same material RECORD off the same table, which is why it
// looked correct, and then evaluated a different expression on it — the flat tint, or a single
// plain-REPEAT XZ tap, with none of the value-noise variation, hex tiling, side projections or
// world-anchoring UV phase the ground applies. On the shipped untextured palette that pinned every
// blade base to the record's flat tint while the ground beside it carried the variation's brightness
// AND saturation jitter, so the base sat off its own ground by an amount that varies with position
// and is largest in the channel furthest from the tint's luminance — measured at 4.4% in blue and
// 1.3% in red at a close pose, and bounded by the full VariationStrength (0.16 on the grass role).
//
// Reading the same record is NOT the invariant; evaluating the same expression on it is. So this
// asserts the call, and asserts the absence of the two shapes a re-derivation takes: a tap on the
// record's albedo texture, and a tint assembled out of its three colour fields. Either one is a
// second definition of the ground's colour, whatever it is named.
TEST(CBTLayout, GrassGroundsBladesOnTheSharedMaterialAlbedoResolve)
{
#if defined(TERRAIN_GRASS_SHADER_SOURCE_DIR)
    const std::string src = SlurpFile(std::string(TERRAIN_GRASS_SHADER_SOURCE_DIR) +
                                      "/terrain_grass_surface.glsl");
    ASSERT_FALSE(src.empty()) << "cannot read terrain_grass_surface.glsl";

    EXPECT_TRUE(std::regex_search(
        src, std::regex(R"(#include\s+"Includes/terrain_material_albedo\.glsl")")))
        << "the grass surface no longer includes the shared terrain albedo resolve";
    EXPECT_TRUE(std::regex_search(src, std::regex(R"(CBT_MaterialAlbedo\s*\()")))
        << "the grass surface no longer calls CBT_MaterialAlbedo, so a blade's base is being "
           "coloured by something other than the ground's own albedo expression";

    const std::string body = StripLineComments(src);
    EXPECT_FALSE(std::regex_search(body, std::regex(R"(texture(Lod)?\s*\(\s*GE_BTEX\s*\(\s*mat\.)")))
        << "the grass surface samples a material record's texture directly again — that is a second "
           "resolve of the terrain's albedo, which is the drift this test exists to stop";
    EXPECT_FALSE(std::regex_search(body, std::regex(R"(vec3\s*\(\s*mat\.AlbedoR)")))
        << "the grass surface assembles a material tint itself again; the tint is only the terrain's "
           "colour after the shared resolve has run the variation on it";
#else
    GTEST_SKIP() << "TERRAIN_GRASS_SHADER_SOURCE_DIR not defined";
#endif
}

// The shipped blend width. Every surviving material costs a full set of taps — albedo, normal and
// ORM, each up to three triplanar projections and each up to three more under hex tiling — so this
// constant is very nearly a direct multiplier on terrain fragment texture traffic.
//
// THE BOUNDARY. 3 is where a four-channel splat stops being approximated: at or below three active
// materials nothing is dropped and the fragment is bitwise the full blend, so only the corners where
// all four are painted together differ from the reference at all. Dropping to 2 makes every
// three-material band an approximation as well and saves a measured 0.204 ms at texel range; going
// to 4 removes the cap entirely and with it the budget this constant exists to be.
//
// Pinned to an exact value rather than range-checked, in both directions: raising it spends frame
// time that is invisible in a diff and only measurable in Release, and lowering it trades away
// reference-identical shading over most of a painted terrain. Either is a decision, not a tweak.
//
// The compile side is covered elsewhere: ShippedSurfaceCompose.CbtTerrainSurfaceComposesAtEveryBlendWidth
// builds the surface at 2, 3 and 4, so this test pins WHICH width ships, not whether others work.
TEST(CBTLayout, SurfaceBlendsThreeMaterialsPerFragment)
{
#if defined(RENDERING_SHADER_INCLUDES_DIR)
    // Comments stripped first, as the mirror tests do: this constant is discussed at length in the
    // block above it, and a commented-out or illustrative value must not be able to satisfy the pin.
    const std::string src = StripLineComments(
        SlurpFile(std::string(RENDERING_SHADER_INCLUDES_DIR) + "/terrain_blend_width.glsl"));
    ASSERT_FALSE(src.empty()) << "cannot read terrain_blend_width.glsl";

    std::smatch match;
    ASSERT_TRUE(std::regex_search(
        src, match, std::regex(R"(#define[ \t]+CBT_MAX_BLEND_MATERIALS[ \t]+(\d+))")))
        << "terrain_blend_width.glsl no longer defines CBT_MAX_BLEND_MATERIALS; the per-fragment "
           "material count is unbounded again";
    EXPECT_EQ(match[1].str(), "3")
        << "the terrain surfaces ship blending " << match[1].str()
        << " materials per fragment instead of 3 — each material is another albedo + normal + ORM "
           "tap set per pixel, and below 3 a plain three-material band stops being reference-exact";
#else
    GTEST_SKIP() << "RENDERING_SHADER_INCLUDES_DIR not defined";
#endif
}

// Neither terrain surface may keep its own copy of the width.
//
// The resolve is parameterized by a width its INCLUDER defines — the only way the GLSL preprocessor
// can hand a constant to an include — so nothing stops a surface from spelling out its own value
// and drifting from the other. A blade tints its base with the ground colour beneath it, so a grass
// copy left behind at a different width shades blades against a blend the ground stopped using:
// visible only where four materials meet or one material is named by two channels, on wind-moving
// geometry, in the one place a screenshot is hardest to compare. Nothing else fails — both shaders
// still compile, and every test that executes the resolve executes it at a width IT chose.
//
// One shared definition removes the drift rather than policing it, and this holds it that way: the
// pin above is only the SHIPPED value if both surfaces actually take their width from that file.
TEST(CBTLayout, NeitherTerrainSurfaceDefinesItsOwnBlendWidth)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(TERRAIN_GRASS_SHADER_SOURCE_DIR) && \
    defined(RENDERING_SHADER_INCLUDES_DIR)
    const std::vector<MirrorSource> surfaces = TerrainMaterialSurfaces();
    ASSERT_EQ(surfaces.size(), 2u) << "the set of material-reading surfaces changed";

    for (const MirrorSource& surface : surfaces)
    {
        // Comments stripped first, as the pin above does: an illustrative or commented-out width
        // must not be able to break this lock.
        const std::string src = StripLineComments(SlurpFile(surface.Path));
        ASSERT_FALSE(src.empty()) << "cannot read " << surface.Path;

        std::smatch match;
        EXPECT_FALSE(std::regex_search(
            src, match, std::regex(R"(#define[ \t]+CBT_MAX_BLEND_MATERIALS[ \t]+(\d+))")))
            << surface.Label
            << " defines its own CBT_MAX_BLEND_MATERIALS instead of including "
               "Includes/terrain_blend_width.glsl — a second copy of the knob, which is how the two "
               "surfaces come to blend different numbers of materials";
        EXPECT_NE(src.find("#include \"Includes/terrain_blend_width.glsl\""), std::string::npos)
            << surface.Label << " does not include the shared blend width";
    }
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR / TERRAIN_GRASS_SHADER_SOURCE_DIR not defined";
#endif
}

// Both terrain surfaces must actually REACH the shared resolve. Taking the shared width says
// nothing about using the shared ranking: a surface that included the width and then blended all
// four channels itself would compile, and would pass the lock above, while diverging from the
// ground exactly as it did before this include existed.
TEST(CBTLayout, BothTerrainSurfacesIncludeTheSharedBlendResolve)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(TERRAIN_GRASS_SHADER_SOURCE_DIR) && \
    defined(RENDERING_SHADER_INCLUDES_DIR)
    const std::vector<MirrorSource> surfaces = TerrainMaterialSurfaces();
    ASSERT_EQ(surfaces.size(), 2u) << "the set of material-reading surfaces changed";

    for (const MirrorSource& surface : surfaces)
    {
        const std::string src = StripLineComments(SlurpFile(surface.Path));
        ASSERT_FALSE(src.empty()) << "cannot read " << surface.Path;
        EXPECT_NE(src.find("#include \"Includes/terrain_blend_resolve.glsl\""), std::string::npos)
            << surface.Label << " no longer includes the shared blend resolve";
        // The resolve is the composition of the two steps; calling either one directly at the call
        // site is how the fold-before-rank order gets re-decided per surface.
        EXPECT_NE(src.find("CBT_ResolveBlendWeights("), std::string::npos)
            << surface.Label << " includes the shared resolve but never calls it";
    }
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR / TERRAIN_GRASS_SHADER_SOURCE_DIR not defined";
#endif
}

// A blade and the ground under it read one surface locate. The terrain fragment and the grass placement
// both call CBT_SurfPagesAt from the shared cbt_surface_pages.glsl, so neither can read a level, a fade
// or a plane the other does not. Locked as a pair: either side growing its own copy is the defect.
TEST(CBTLayout, TheGroundAndTheGrassReadTheSurfacePagesThroughOneLocate)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(TERRAIN_GRASS_SHADER_SOURCE_DIR)
    const std::string shared =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface_pages.glsl"));
    const std::string ground =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl"));
    const std::string grass =
        StripLineComments(SlurpFile(std::string(TERRAIN_GRASS_SHADER_SOURCE_DIR) + "/grass_surface_pages.glsl"));
    const std::string groundHeight =
        StripLineComments(SlurpFile(std::string(TERRAIN_GRASS_SHADER_SOURCE_DIR) + "/grass_ground_height.glsl"));
    ASSERT_FALSE(shared.empty()) << "cannot read cbt_surface_pages.glsl";
    ASSERT_FALSE(ground.empty()) << "cannot read cbt_surface.glsl";
    ASSERT_FALSE(grass.empty()) << "cannot read grass_surface_pages.glsl";
    ASSERT_FALSE(groundHeight.empty()) << "cannot read grass_ground_height.glsl";

    EXPECT_NE(shared.find("CBTSurfacePages CBT_SurfPagesAt("), std::string::npos)
        << "the shared include no longer owns the surface locate";
    for (const auto& [label, source] : {std::pair<const char*, const std::string*>{"cbt_surface.glsl", &ground},
                                        std::pair<const char*, const std::string*>{"grass_ground_height.glsl",
                                                                                   &groundHeight}})
    {
        EXPECT_NE(source->find("#include \"cbt_surface_pages.glsl\""), std::string::npos)
            << label << " does not include the shared surface locate";
        EXPECT_EQ(source->find("CBT_PageLocate("), std::string::npos)
            << label << " walks the surface table itself instead of through CBT_SurfPagesAt";
    }
    EXPECT_NE(ground.find("CBT_SurfPagesAt(sIn.uv0, pixelFootprintWS,"), std::string::npos)
        << "the terrain fragment no longer reads its surface pages through the shared locate";
    EXPECT_NE(grass.find("CBT_SurfPagesAt(uv, footprint,"), std::string::npos)
        << "the grass no longer reads its surface pages through the shared locate";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR / TERRAIN_GRASS_SHADER_SOURCE_DIR not defined";
#endif
}

// Flag bits are the one part of the record the GLSL mirror carries as a LITERAL rather than as a
// parsed field, so the struct-layout lock above cannot see them drift. The surface gates its
// metallic read on this bit: a mirror that drifted would either shade every ORM material as a black
// mirror or never read metal at all, and both look like content problems from the outside.
TEST(CBTLayout, GlslMirrorsTheOrmMetallicFlagBit)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string src =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl"));
    ASSERT_FALSE(src.empty()) << "cannot read cbt_surface.glsl";

    std::smatch m;
    ASSERT_TRUE(std::regex_search(
        src, m, std::regex(R"(const\s+uint\s+CBT_MATFLAG_ORM_HAS_METALLIC\s*=\s*([0-9]+)u?\s*;)")))
        << "cbt_surface.glsl no longer declares CBT_MATFLAG_ORM_HAS_METALLIC";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kTerrainMaterialFlagOrmHasMetallic)
        << "the GLSL metallic flag bit drifted from kTerrainMaterialFlagOrmHasMetallic";

    // And the surface must actually gate on it — a declared-but-unread constant is the state this
    // whole flag was in before the ORM sampling landed.
    EXPECT_TRUE(std::regex_search(src, std::regex(R"(Flags\s*&\s*CBT_MATFLAG_ORM_HAS_METALLIC)")))
        << "cbt_surface.glsl declares the metallic flag but never tests it";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The Planar projection bit, mirrored as a literal in the shared albedo include: a drift either
// projects every orthophoto triplanar again or flattens a tiling material onto the footprint.
TEST(CBTLayout, GlslMirrorsThePlanarProjectionFlagBit)
{
#if defined(RENDERING_SHADER_INCLUDES_DIR)
    const std::string src = StripLineComments(
        SlurpFile(std::string(RENDERING_SHADER_INCLUDES_DIR) + "/terrain_material_albedo.glsl"));
    ASSERT_FALSE(src.empty()) << "cannot read terrain_material_albedo.glsl";

    std::smatch m;
    ASSERT_TRUE(std::regex_search(
        src, m, std::regex(R"(const\s+uint\s+CBT_MATFLAG_PLANAR\s*=\s*([0-9]+)u?\s*;)")))
        << "terrain_material_albedo.glsl no longer declares CBT_MATFLAG_PLANAR";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kTerrainMaterialFlagPlanar)
        << "the GLSL planar flag bit drifted from kTerrainMaterialFlagPlanar";
    EXPECT_TRUE(std::regex_search(src, std::regex(R"(Flags\s*&\s*CBT_MATFLAG_PLANAR)")))
        << "terrain_material_albedo.glsl declares the planar flag but never tests it";
#else
    GTEST_SKIP() << "RENDERING_SHADER_INCLUDES_DIR not defined";
#endif
}

// What Planar MEANS, read from the shipped source: the material's albedo, normal and ORM each take
// one tap at uv.Planar when the flag is set, and uv.Planar is derived from the terrain's footprint
// UV, not from the world position the triplanar sets use. The footprint UV must reach the context
// from both surfaces: the ground passes sIn.uv0, and the grass passes the footprint UV it derives
// under the blade, so a blade's base keeps landing on the colour of the ground beside it.
//
// THE V DIRECTION. CBT_TerrainToWorldXZ maps the footprint UV's y to world +Z, the world is +Z
// north, and an image file stores its north row first. So uv.Planar must reverse V (row 0 on the
// largest-Z edge) or every north-up orthophoto lands mirrored north to south, which looks like a
// plausible terrain and is wrong everywhere off the east-west center line. Its gradients reverse
// with it, and the normal arm, which folds on the Y-facing projection's frame, must negate tangent V
// for the same reason: a +t.y there lights every Planar bump from the wrong side.
//
// A planet's uv0 is a cube-face UV, so the ground clears the Planar bit on a sphere and the
// material shades Triplanar there rather than repeating per face.
TEST(CBTLayout, PlanarMaterialsTapEveryMapOnceAtTheFootprintUV)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(RENDERING_SHADER_INCLUDES_DIR) && \
    defined(TERRAIN_GRASS_SHADER_SOURCE_DIR)
    const std::string albedo = StripLineComments(
        SlurpFile(std::string(RENDERING_SHADER_INCLUDES_DIR) + "/terrain_material_albedo.glsl"));
    const std::string surface =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl"));
    const std::string layout =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl"));
    const std::string grass = StripLineComments(SlurpFile(
        std::string(TERRAIN_GRASS_SHADER_SOURCE_DIR) + "/grass_root_ground_color.glsl"));
    ASSERT_FALSE(albedo.empty());
    ASSERT_FALSE(surface.empty());
    ASSERT_FALSE(layout.empty());
    ASSERT_FALSE(grass.empty());

    EXPECT_TRUE(std::regex_search(
        albedo, std::regex(R"(footprint\s*=\s*clamp\(\s*tc\.terrainUV\s*\*\s*footprintScale\s*,\s*vec2\(0\.0\)\s*,\s*vec2\(1\.0\)\s*\))")))
        << "CBT_MaterialUVs no longer derives the Planar footprint from the terrain's footprint UV, "
           "clamped to the authored size";
    EXPECT_TRUE(std::regex_search(
        albedo, std::regex(R"(uv\.Planar\s*=\s*vec2\(\s*footprint\.x\s*,\s*1\.0\s*-\s*footprint\.y\s*\)\s*\*\s*planarTiling)")))
        << "uv.Planar no longer puts image row 0 on the north (largest-Z) edge; a north-up "
           "orthophoto lands mirrored";
    EXPECT_TRUE(std::regex_search(
        albedo, std::regex(R"(planarRate\s*=\s*vec2\(\s*footprintScale\.x\s*,\s*-\s*footprintScale\.y\s*\)\s*\*\s*planarTiling)")))
        << "the Planar gradients no longer reverse V with the UV they belong to";
    EXPECT_TRUE(std::regex_search(
        albedo, std::regex(R"(if\s*\(\s*CBT_MatIsPlanar\(mat\)\s*\)\s*return\s+CBT_PlanarTap\(slot,\s*mat\.AlbedoTex,\s*mat\.HexRotStrength,\s*uv\s*\))")))
        << "CBT_MaterialAlbedo does not take a Planar material's albedo at uv.Planar";
    EXPECT_TRUE(std::regex_search(
        surface, std::regex(R"(if\s*\(\s*CBT_MatIsPlanar\(mat\)\s*\)\s*return\s+CBT_PlanarTap\(slot,\s*mat\.OrmTex,\s*mat\.HexRotStrength,\s*uv\s*\))")))
        << "CBT_MaterialOrm does not take a Planar material's ORM at uv.Planar";

    // The normal arm: decoded at uv.Planar, folded and swizzled on the XZ frame.
    EXPECT_TRUE(std::regex_search(
        surface,
        std::regex(R"(if\s*\(\s*CBT_MatIsPlanar\(mat\)\s*\)\s*\{\s*vec3\s+t\s*=\s*CBT_ProjNormalFromSample\(\s*CBT_PlanarTap\(\s*CBT_LAYER_SLOT\(layerOrd,\s*1u\),\s*mat\.NormalTex,\s*mat\.HexRotStrength,\s*uv\s*\)\s*,[^;]*;\s*return\s+vec3\(\s*vec2\(\s*t\.x\s*,\s*-\s*t\.y\s*\)\s*\+\s*n\.xz\s*,\s*abs\(t\.z\)\s*\*\s*n\.y\)\.xzy\s*;)")))
        << "CBT_MaterialNormal's Planar arm is not the XZ-frame fold with tangent V reversed";
    // EDGE SAMPLING. An image that covers the terrain once is sampled clamp-to-edge: on REPEAT a
    // tap at u or v = 0 or 1 filters the opposite edge in, and the footprint clamp puts every
    // overhang sample exactly there. Both surfaces must define it on the ANISOTROPIC clamp preset.
    EXPECT_TRUE(std::regex_search(
        albedo, std::regex(R"(uv\.PlanarEdgeClamp\s*=\s*planarTiling\s*<=\s*1\.0\s*;)")))
        << "a Planar image at Tiling 1 no longer selects clamp-to-edge sampling";
    EXPECT_TRUE(std::regex_search(
        albedo, std::regex(R"(if\s*\(\s*uv\.PlanarEdgeClamp\s*\)\s*return\s+CBT_LAYER_TAP_EDGE\(\s*slot\s*,\s*tex\s*,\s*uv\.Planar\s*,)")))
        << "CBT_PlanarTap no longer takes the clamp-to-edge tap for an image that covers the terrain once";
    for (const std::string* src : {&surface, &grass})
        EXPECT_TRUE(std::regex_search(
            *src, std::regex(R"(#define\s+CBT_LAYER_TEX_EDGE\(texIdx\)[^\n]*GE_TS_CLAMP_ANISO\b)")))
            << "a terrain surface's CBT_LAYER_TEX_EDGE is not the anisotropic clamp-to-edge preset "
               "(GE_TS_CLAMP_ANISO); the isotropic GE_TS_CLAMP blurs the image at grazing angles";
    EXPECT_TRUE(std::regex_search(
        surface, std::regex(R"(if\s*\(\s*isSphere\s*\)\s*mat\.Flags\s*&=\s*~\s*CBT_MATFLAG_PLANAR\s*;)")))
        << "the ground no longer clears the Planar bit on a sphere, where uv0 is a cube-face UV";
    // The frame the arm assumes: the footprint UV's x runs along world X and its y along world Z.
    EXPECT_TRUE(std::regex_search(
        layout, std::regex(R"(vec2\s+CBT_TerrainToWorldXZ\(vec2\s+uv,\s*CBTFrameParams\s+fp\)\s*\{\s*precise\s+vec2\s+world\s*=\s*fma\(\s*uv\s*,\s*fp\.terrainSize\.xy\s*,\s*fp\.terrainOrigin\.xy\s*\)\s*;)")))
        << "the footprint UV no longer maps (x, y) to world (X, Z) as written; re-derive the "
           "Planar normal arm's swizzle";

    EXPECT_TRUE(std::regex_search(
        surface, std::regex(R"(CBT_BuildTriplanarCtx\(\s*sIn\.positionRelWS\s*,\s*normalWS\s*,\s*sIn\.uv0\s*\))")))
        << "the ground no longer hands the footprint UV (sIn.uv0) to the material context";
    EXPECT_TRUE(std::regex_search(
        grass, std::regex(R"(CBT_BuildTriplanarCtx\(\s*rootRelWS\s*,[^;]*,\s*uv\s*\)\s*;)")))
        << "the grass no longer hands its footprint UV to the material context";
#else
    GTEST_SKIP() << "shader source directories not defined";
#endif
}

// Texture PRESENCE bits. The compat profile resolves every bindless index to the unbound
// sentinel, so an index test reads "untextured" for every layer there and the surface returns its
// tint before taking a tap — a bound texture that never renders. These flags are the presence
// answer, and this pins the GLSL mirrors (both surfaces) to the C++ bits and pins that each one
// is actually TESTED, which is exactly the state the metallic flag was caught in above.
TEST(CBTLayout, GlslMirrorsTheTexturePresenceFlagBits)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string src =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl"));
    ASSERT_FALSE(src.empty()) << "cannot read cbt_surface.glsl";

    const struct
    {
        const char* name;
        uint32_t expected;
    } kBits[] = {
        {"CBT_MATFLAG_HAS_ALBEDO", kTerrainMaterialFlagHasAlbedo},
        {"CBT_MATFLAG_HAS_NORMAL", kTerrainMaterialFlagHasNormal},
        {"CBT_MATFLAG_HAS_ORM", kTerrainMaterialFlagHasOrm},
    };
    for (const auto& bit : kBits)
    {
        std::smatch m;
        const std::string pattern =
            std::string(R"(const\s+uint\s+)") + bit.name + R"(\s*=\s*([0-9]+)u?\s*;)";
        ASSERT_TRUE(std::regex_search(src, m, std::regex(pattern)))
            << "cbt_surface.glsl no longer declares " << bit.name;
        EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), bit.expected)
            << "the GLSL presence bit drifted from the C++ value for " << bit.name;
        EXPECT_TRUE(std::regex_search(src, std::regex(std::string("Flags\\s*&\\s*") + bit.name)))
            << bit.name << " is declared but never tested";
    }
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The CBT draw has no instance record, so the vertex modifier sets the instance flags from the
// terrain params row. CBTInstanceFlagsTests checks the mapping; this checks the wiring.
TEST(CBTLayout, TheVertexModifierWritesTheFlagsFromTheTerrainRow)
{
    const std::string src =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_vertex_modifier.glsl"));
    ASSERT_FALSE(src.empty()) << "cannot read cbt_vertex_modifier.glsl";
    EXPECT_NE(src.find("void ModifyVertex(inout VertexOutput v, inout InstanceData inst)"), std::string::npos)
        << "the modifier cannot change the instance flags the adapter passes to the fragment";
    EXPECT_NE(src.find("inst.flags = CBT_InstanceFlags(terrains[0].Flags);"), std::string::npos)
        << "the modifier does not set the instance flags from the terrain params row";
}

// PROJECTION AXES of the triplanar normal blend, derived rather than transcribed.
//
// CBT's terrain mesh carries no vertex tangents: each projection's tangent frame IS its world axis
// pair, and CBT_MaterialUVs is what declares that pair (uv.XZ = pos.xz => U is world X, V is world
// Z). CBT_MaterialNormal then folds the base normal in on those same two axes and swizzles the
// result back to world orientation. The two functions have to agree, and nothing else can see it
// when they stop: a wrong swizzle still compiles, still renders, and only lights detail from the
// wrong side.
//
// So this reads each projection's axis pair out of CBT_MaterialUVs and DERIVES the swizzle that
// projection must carry, rather than asserting the swizzle the shader happens to have — a
// transcribed expectation would pass by construction and pin nothing. Concretely: this shader
// projects the X-facing plane as pos.yz, so its swizzle must be .zxy; triplanar_pbr.glsl projects
// that plane as pos.zy and correctly uses .zyx, and copying that here would swap this projection's
// world Y and Z and tilt cliff detail the wrong way.
//
// WHAT THIS DOES NOT PIN: the SIGN of tangent Y. A globally inverted green channel is
// self-consistent across all three projections and satisfies every assertion below while rendering
// each authored bump as a dent, and a flip written into CBT_DecodeProjNormal instead of into the
// swizzle never reaches these patterns at all. The sign is pinned by CBTProjNormalSignTests.cpp,
// which executes the extracted decode instead of reading it. The convention it encodes is the
// standard_pbr mesh path's: the same normal map must light an authored bump the same way on
// terrain and on a mesh. A change to the sign convention has to be re-verified against the mesh
// path at runtime, not here.
TEST(CBTLayout, TriplanarNormalSwizzlesFollowTheProjectionAxesTheUVsDeclare)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(RENDERING_SHADER_INCLUDES_DIR)
    // The two halves of the agreement now live in two files: CBT_MaterialUVs declares the axis
    // pairs from the shared albedo include, and CBT_MaterialNormal swizzles against them in
    // cbt_surface.glsl. Both are read, because the point of the test is that they agree.
    const std::string uvSrc = StripLineComments(
        SlurpFile(std::string(RENDERING_SHADER_INCLUDES_DIR) + "/terrain_material_albedo.glsl"));
    const std::string normalSrc =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl"));
    ASSERT_FALSE(uvSrc.empty()) << "cannot read terrain_material_albedo.glsl";
    ASSERT_FALSE(normalSrc.empty()) << "cannot read cbt_surface.glsl";
    const std::string src = uvSrc + "\n" + normalSrc;

    // World component index of an axis letter, so a swizzle can be indexed by world axis.
    const auto axisIndex = [](char c) { return c == 'x' ? 0 : (c == 'y' ? 1 : 2); };

    struct Projection
    {
        const char* Member; // CBTMaterialUV member: this projection's UV set
        const char* Plane;  // for failure messages
    };
    const Projection kProjections[] = {
        {"XY", "Z-facing"},
        {"XZ", "Y-facing (flat ground's single tap)"},
        {"YZ", "X-facing"},
    };

    for (const Projection& proj : kProjections)
    {
        // 1. Which world axes does this projection's UV set actually span?
        std::smatch uvMatch;
        const std::regex uvRe(R"(uv\.)" + std::string(proj.Member) +
                              R"(\s*=\s*tc\.pos\.([xyz])([xyz]))");
        ASSERT_TRUE(std::regex_search(src, uvMatch, uvRe))
            << "CBT_MaterialUVs no longer derives uv." << proj.Member
            << " from tc.pos; the handedness derivation has no axis pair to work from";
        const char uAxis = uvMatch[1].str()[0];
        const char vAxis = uvMatch[2].str()[0];
        // The projection's own axis is the one its UVs do not span.
        char nAxis = 'x';
        for (const char c : {'x', 'y', 'z'})
        {
            if (c != uAxis && c != vAxis)
                nAxis = c;
        }

        // 2. How does CBT_MaterialNormal fold and swizzle that same projection?
        std::smatch nMatch;
        // `[^;]*` spans whatever else the decode call carries after the UV set — the compat
        // profile's explicit gradients ride there. It stops at the call's own semicolon, so the
        // pairing this test derives (this projection's UV set to this projection's swizzle) is
        // still the thing being matched; only the argument list is allowed to grow.
        const std::regex nRe(
            R"(uv\.)" + std::string(proj.Member) +
            R"([^;]*\);\s*acc\s*\+=\s*w\.([xyz])\s*\*\s*vec3\(t\.xy\s*\+\s*n\.([xyz])([xyz])\s*,\s*abs\(t\.z\)\s*\*\s*n\.([xyz])\)\.([xyz])([xyz])([xyz])\s*;)");
        ASSERT_TRUE(std::regex_search(src, nMatch, nRe))
            << "CBT_MaterialNormal's " << proj.Plane
            << " block is not in the shape this test can read; re-derive it rather than relaxing "
               "the pattern";

        // 3. The blend weight is indexed by world axis (CBT_TriplanarWeights takes componentwise
        //    powers of the surface normal), so the weight a projection accumulates under is the
        //    axis its UVs do NOT span — its own. Swapping two of them still sums to 1 and still
        //    renders, but weights each plane by how strongly the surface faces a DIFFERENT one.
        EXPECT_EQ(nMatch[1].str()[0], nAxis)
            << proj.Plane << ": accumulated under w." << nMatch[1].str()[0] << ", but uv."
            << proj.Member << " spans " << uAxis << vAxis << " so this plane's own axis is "
            << nAxis;

        // 4. The base normal must fold in on the SAME axes the UVs span. Folding n.xy into a
        //    projection whose UVs are pos.xz mixes two different tangent frames.
        EXPECT_EQ(nMatch[2].str()[0], uAxis)
            << proj.Plane << ": base normal folded on the wrong U axis";
        EXPECT_EQ(nMatch[3].str()[0], vAxis)
            << proj.Plane << ": base normal folded on the wrong V axis";
        EXPECT_EQ(nMatch[4].str()[0], nAxis)
            << proj.Plane << ": tangent Z scaled by the wrong world axis of the base normal";

        // 5. The guard that admits the tap must test the SAME weight the tap accumulates under.
        //    A guard on another axis skips a plane the surface is facing (flat ground loses its
        //    only tap) or admits one it is edge-on to.
        std::smatch gMatch;
        // The leading `[^;]*` spans the decode call's other arguments (the layer ordinal, and the
        // compat profile's gradients after the UV set); it cannot cross the statement's semicolon,
        // so the guard and the UV set it admits still have to be the same call.
        const std::regex gRe(R"(if\s*\(\s*w\.([xyz])\s*>\s*0\.0\s*\)\s*\{\s*vec3\s+t\s*=\s*)"
                             R"(CBT_DecodeProjNormal\([^;]*uv\.)" +
                             std::string(proj.Member) + R"([,\)])");
        ASSERT_TRUE(std::regex_search(src, gMatch, gRe))
            << "CBT_MaterialNormal's " << proj.Plane << " tap is no longer guarded in the shape "
                                                        "this test can read";
        EXPECT_EQ(gMatch[1].str()[0], nAxis)
            << proj.Plane << ": guarded on w." << gMatch[1].str()[0] << " but accumulates this "
            << "plane, whose own axis is " << nAxis;

        // 6. The swizzle routes the pre-swizzle vector (U-contribution, V-contribution,
        //    N-contribution) back to the world axes those contributions belong to. Indexed by
        //    world axis, the swizzle letter is therefore x on the U axis, y on the V axis and z on
        //    the projection axis. Any other arrangement mirrors or rotates this projection.
        const char swizzle[3] = {nMatch[5].str()[0], nMatch[6].str()[0], nMatch[7].str()[0]};
        EXPECT_EQ(swizzle[axisIndex(uAxis)], 'x')
            << proj.Plane << ": world " << uAxis << " does not take the U contribution (uv."
            << proj.Member << " spans " << uAxis << vAxis << ")";
        EXPECT_EQ(swizzle[axisIndex(vAxis)], 'y')
            << proj.Plane << ": world " << vAxis << " does not take the V contribution (uv."
            << proj.Member << " spans " << uAxis << vAxis << ")";
        EXPECT_EQ(swizzle[axisIndex(nAxis)], 'z')
            << proj.Plane << ": world " << nAxis
            << " does not take the surface-normal contribution";
    }
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The three maps must use the same hex placement for a projection. Rebuilding the
// lattice per texture also gives the right color, so a pixel comparison misses it.
TEST(CBTLayout, TerrainMapsShareHexTapsPerProjection)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(RENDERING_SHADER_INCLUDES_DIR)
    std::string albedo = StripLineComments(
        SlurpFile(std::string(RENDERING_SHADER_INCLUDES_DIR) + "/terrain_material_albedo.glsl"));
    std::string surface =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl"));
    ASSERT_FALSE(albedo.empty());
    ASSERT_FALSE(surface.empty());
    const auto space = [](unsigned char c) { return std::isspace(c) != 0; };
    std::erase_if(albedo, space);
    std::erase_if(surface, space);

    EXPECT_NE(albedo.find("#ifndefCBT_HEX_TAPS_PER_MATERIALtaps=CBT_BuildHexTaps("), std::string::npos);
    EXPECT_NE(albedo.find("#ifdefCBT_HEX_TAPS_PER_MATERIALif(mat.HexRotStrength"), std::string::npos);

    // Planar materials use the horizontal slot in place of the XZ projection.
    EXPECT_NE(albedo.find("uv.HexXZ=CBT_BuildHexTaps(uv.Planar,"), std::string::npos);
    EXPECT_NE(albedo.find("uv.dPlanardy,uv.HexXZ)"), std::string::npos);
    for (const std::string axis : {"XY", "XZ", "YZ"})
    {
        SCOPED_TRACE(axis);
        const std::string setup = "uv.Hex" + axis + "=CBT_BuildHexTaps(uv." + axis + ",";
        EXPECT_NE(albedo.find(setup), std::string::npos);
        const std::string inputs = "uv." + axis + ",uv.d" + axis + "dx,uv.d" + axis +
                                   "dy,uv.Hex" + axis + ")";
        EXPECT_NE(albedo.find("mat.AlbedoTex,mat.HexRotStrength," + inputs), std::string::npos);
        EXPECT_NE(surface.find("mat.OrmTex,mat.HexRotStrength," + inputs), std::string::npos);
        EXPECT_NE(surface.find("CBT_DecodeProjNormal(layerOrd,mat," + inputs), std::string::npos);
    }
#else
    GTEST_SKIP() << "Terrain shader source directories unavailable";
#endif
}

// The terrain surface takes its far normal's level from the level rule in CBTHeightChainShim, so the
// fade it proves is the one drawn, and hands the terrain shadow its head-on footprint, which the
// shadow widens by the same rule (TerrainShadowMap.FootprintWidensByTheDrawsLevelRule). A surface
// that read the grazing level as lambda + log2(spread) or widened the footprint by the bare spread
// would switch the footprint on at lambda 0, the ring a ridge field cuts into a staircase.
TEST(CBTHeightChainShim, SurfaceTakesTheGrazingFootprintFromTheLevelRule)
{
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl";
    const std::string src = SlurpFile(path);
    ASSERT_FALSE(src.empty()) << "cannot read " << path;
    EXPECT_NE(src.find("float grazingLambda = CBT_GrazingLevel(lambda, spread);"), std::string::npos)
        << "the far normal's level comes from the level rule";
    EXPECT_NE(src.find("receiver.Footprint = eyeDistance * pixelAngle;"), std::string::npos)
        << "the terrain shadow takes the head-on footprint and widens it by the shared rule";
    EXPECT_NE(src.find("CBT_ShadowReceiver(ray.Distance, ray.PixelAngle, ray.ToEye, smoothNormal, lambda)"),
              std::string::npos)
        << "the shared rule widens by the draw level the surface's own fade uses";
    EXPECT_EQ(src.find("lambda + log2(spread)"), std::string::npos) << "the grazing level skips the fade";
    EXPECT_EQ(src.find("pixelAngle * spread;"), std::string::npos) << "the shadow's footprint skips the fade";
}

// Both far arms of the planar surface set the terrain shadow's receiver through one function, at the draw level
// of the fragment's distance; without it, far ground reads the map once a pixel and aliases into bands (#6843).
// The paged arm takes its view ray in the draw's uniform branch, where derivatives are defined.
TEST(CBTHeightChainShim, BothFarArmsSetTheShadowReceiver)
{
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl";
    const std::string src = SlurpFile(path);
    ASSERT_FALSE(src.empty()) << "cannot read " << path;
    const size_t pagedLocate = src.find("if (spN.SurfacePagedPlanes != 0u)");
    const size_t pagedArm = src.find("if (surfPages.Resolved)", pagedLocate);
    const size_t chainArm = src.find("else if (CBT_HAS_NORMALMAP(tp, normalmapIdx))", pagedArm);
    const size_t atlasArm = src.find("else if (spN.AtlasBacked != 0u)", chainArm);
    ASSERT_NE(pagedLocate, std::string::npos);
    ASSERT_NE(pagedArm, std::string::npos);
    ASSERT_NE(chainArm, std::string::npos);
    ASSERT_NE(atlasArm, std::string::npos);
    const std::string locate = src.substr(pagedLocate, pagedArm - pagedLocate);
    const std::string paged = src.substr(pagedArm, chainArm - pagedArm);
    const std::string chain = src.substr(chainArm, atlasArm - chainArm);
    EXPECT_NE(locate.find("CBT_SurfViewRay("), std::string::npos)
        << "the paged arm takes the view ray where the derivatives are defined";
    EXPECT_NE(paged.find("CBT_SetShadowReceiver(CBT_ShadowReceiver("), std::string::npos)
        << "paged ground sets no receiver, so it never reads the lit field";
    EXPECT_NE(paged.find("CBT_ChainLevel(pagedRay.Distance, levelEye.w)"), std::string::npos)
        << "paged ground takes the draw level of its distance, as the chain arm does";
    EXPECT_NE(paged.find("if (pagedLambda > 0.0)"), std::string::npos)
        << "paged ground sets its receiver only above draw level 0, as the chain arm does";
    EXPECT_NE(chain.find("CBT_ChainLevel(ray.Distance, eye.w)"), std::string::npos);
    EXPECT_NE(chain.find("CBT_SetShadowReceiver(receiver)"), std::string::npos)
        << "the normal-chain ground sets its receiver through the shared function";
    size_t assignments = 0;
    for (size_t at = src.find("ge_ShadowReceiverFootprint = "); at != std::string::npos;
         at = src.find("ge_ShadowReceiverFootprint = ", at + 1))
        ++assignments;
    EXPECT_EQ(assignments, 1u) << "one function sets the receiver for both arms";
}

// A paged draw has a level rule (eye.w > 0) and no height chain (lattice.x = 0), and the header of a chain that was
// never built is zero. So the drawn corner tests for lattice 0 before it compares the chain's header with the lattice;
// else far paged corners read an empty chain.
TEST(CBTHeightChainShim, TheDrawnCornerReadsNoChainForLatticeZero)
{
    const std::string src =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_vertex_modifier.glsl"));
    ASSERT_FALSE(src.empty()) << "cannot read cbt_vertex_modifier.glsl";
    const size_t function = src.find("float CBT_DrawnCornerHeight(");
    ASSERT_NE(function, std::string::npos);
    const size_t headerCompare = src.find("gCbtChain.Words[0] != p.lattice.x", function);
    const size_t chainRead = src.find("CBT_ChainDrawnHeight(", function);
    ASSERT_NE(headerCompare, std::string::npos);
    ASSERT_NE(chainRead, std::string::npos);
    const std::string gate = src.substr(function, headerCompare - function);
    EXPECT_NE(gate.find("p.lattice.x == 0u ||"), std::string::npos)
        << "a paged draw with a zeroed chain header passes the header compare and draws its corners from an empty chain";
    EXPECT_LT(headerCompare, chainRead) << "the corner reads the chain before its gate";
}

// The terrain reads its inputs at the pixel center. A centroid input moves away from the center on a
// partly covered MSAA pixel, so the splat and the shadow read their sharp fields at another place
// there: a dotted line along each facet edge. The surface refuses to compile with centroid inputs.
TEST(CBTHeightChainShim, SurfaceRefusesCentroidInputs)
{
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl";
    const std::string src = SlurpFile(path);
    ASSERT_FALSE(src.empty()) << "cannot read " << path;
    const size_t guard = src.find("#if defined(GE_SURFACE_INPUTS_AT_CENTROID)\n#error");
    ASSERT_NE(guard, std::string::npos) << "the surface refuses centroid inputs";
    EXPECT_LT(guard, src.find("SurfaceOutput EvaluateSurface(SurfaceInput sIn)"))
        << "the refusal comes before the surface reads an input";
}

// The ground's variation reads the fragment's point from the planet's center, and CBT_MaterialAlbedo passes
// that point on, so one planet shows one pattern wherever its entity stands. Keyed on the world position, the
// same planet at (8192, 0, -4096) reads other noise cells than at the origin.
TEST(CBTPlanetShading, GroundVariationReadsThePointFromThePlanetsCenter)
{
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl";
    const std::string src = SlurpFile(path);
    ASSERT_FALSE(src.empty()) << "cannot read " << path;
    EXPECT_NE(src.find("const vec3 planetLocal = sIn.positionWS - gCbtSurf.Params.PlanetCenter.xyz;"),
              std::string::npos)
        << "the planet-local point is the fragment from the planet's center";
    EXPECT_NE(src.find("CBT_MaterialAlbedo(layerOrd, mat, tpc, uv, planetLocal, pixelFootprintWS)"), std::string::npos)
        << "the ground's albedo keys its variation on the planet-local point";
    EXPECT_EQ(src.find("CBT_MaterialAlbedo(layerOrd, mat, tpc, uv, sIn.positionWS"), std::string::npos)
        << "the ground's albedo keys its variation on the world position";

    const std::string albedoPath = std::string(RENDERING_SHADER_INCLUDES_DIR) + "/terrain_material_albedo.glsl";
    const std::string albedo = SlurpFile(albedoPath);
    ASSERT_FALSE(albedo.empty()) << "cannot read " << albedoPath;
    EXPECT_NE(albedo.find("return CBT_ApplyMaterialVariation(tint, variationPos, mat, footprintWS);"), std::string::npos)
        << "CBT_MaterialAlbedo keys the variation on another point than the one its caller passes";
}

// The material TABLE contract: one record type, indexed by slot ID, sized so a full table is a
// trivial upload. Field-by-field GLSL agreement is locked in GlslSurfaceStructsMatchCppStd430;
// here it is the size, the table arithmetic and the "unbound falls back to the scalar" defaults.
TEST(CBTLayout, TerrainMaterialRecordContract)
{
    EXPECT_EQ(sizeof(TerrainMaterialRecord), 80u); // 20 x 4B std430, all-scalar => stride == sizeof
    EXPECT_EQ(sizeof(TerrainMaterialRecord) % 16u, 0u) << "std430 array stride must stay 16-aligned";

    // 8-bit slot IDs, so a terrain's whole table is 20 KiB — cheap enough to rewrite on a render-
    // origin rebase rather than tracking dirty ranges.
    EXPECT_EQ(kMaxTerrainMaterials, 256u);
    EXPECT_EQ(kMaxTerrainMaterials * sizeof(TerrainMaterialRecord), 20480u);
    EXPECT_EQ(kMaxTerrainMaterials - 1u, 255u) << "a slot ID must fit in a uint8";

    // The splat still carries exactly four weights; what changes is what they point at.
    EXPECT_EQ(kTerrainLayerRoleCount, 4u);

    // Flag bits are distinct and single-bit — they are packed into one uint the shader tests.
    EXPECT_EQ(kTerrainMaterialFlagHexTiling, 1u);
    EXPECT_EQ(kTerrainMaterialFlagRetired, 2u);
    EXPECT_EQ(kTerrainMaterialFlagOrmHasMetallic, 4u);

    // A default record is fully UNBOUND: every texture slot is the reserved bindless sentinel, so
    // the fragment shades it from the tint and the paired scalars. A zero-filled table entry (the
    // fallback for an unused slot) must therefore never sample a texture.
    const TerrainMaterialRecord defaultRecord{};
    EXPECT_EQ(defaultRecord.AlbedoTex, kTerrainMaterialUnboundTexture);
    EXPECT_EQ(defaultRecord.NormalTex, kTerrainMaterialUnboundTexture);
    EXPECT_EQ(defaultRecord.OrmTex, kTerrainMaterialUnboundTexture);
    EXPECT_EQ(defaultRecord.Flags, 0u);
    EXPECT_FLOAT_EQ(defaultRecord.Tiling, 1.0f);
    EXPECT_FLOAT_EQ(defaultRecord.VariationStrength, 0.0f);
    EXPECT_FLOAT_EQ(defaultRecord.HexRotStrength, 0.0f);

    // The three paired scalars default to the MULTIPLIER IDENTITY, so a record that binds a map
    // passes it through untrimmed until an author says otherwise. Pinned here because this is the
    // GPU mirror of TerrainMaterialEntry and nothing else can see the two drift: the table tests
    // author every scalar explicitly (AuthorTerrainMaterialRecord overwrites all three), so a
    // struct default that stopped being 1.0 would shade every bound map through a trim nobody
    // asked for and no other test would notice.
    EXPECT_FLOAT_EQ(defaultRecord.Roughness, 1.0f);
    EXPECT_FLOAT_EQ(defaultRecord.Ao, 1.0f);
    EXPECT_FLOAT_EQ(defaultRecord.NormalStrength, 1.0f);
}

// The four default records ARE the untextured terrain palette: the editor swatch, both terrain
// domains and the grass blade colour all resolve here, so these values are what an un-authored
// terrain looks like. Two columns are load-bearing and neither is visible at a glance.
//
// The ROUGHNESS column is the shading these records took over. Until the table shipped, the surface
// blended TerrainGPUParams::LayerRoughness — four scalars nothing ever wrote, so their struct
// defaults were the shipped look. Those four numbers are spelled out below because that source is
// gone: they are no longer derivable from anything, and changing one silently re-shades every
// un-authored terrain in the engine.
TEST(CBTLayout, DefaultTerrainMaterialsCarryTheShippedPalette)
{
    ASSERT_EQ(std::size(kDefaultTerrainMaterials),
              static_cast<size_t>(GameEngine::Terrain::kMaxTerrainMaterialLayers));

    // grass / rock / dirt / snow — linear RGB, the order the splat blends its channels.
    const float kTints[4][3] = {
        {0.10f, 0.16f, 0.035f}, {0.55f, 0.50f, 0.42f}, {0.50f, 0.38f, 0.25f}, {0.90f, 0.92f, 0.95f}};
    // The values TerrainGPUParams::LayerRoughness defaulted to, which the surface blended before it
    // resolved roughness through a record.
    const float kRoughness[4] = {0.85f, 0.65f, 0.75f, 0.90f};

    for (size_t role = 0; role < std::size(kDefaultTerrainMaterials); ++role)
    {
        const TerrainMaterialRecord& material = kDefaultTerrainMaterials[role];
        EXPECT_FLOAT_EQ(material.AlbedoR, kTints[role][0]) << "role " << role;
        EXPECT_FLOAT_EQ(material.AlbedoG, kTints[role][1]) << "role " << role;
        EXPECT_FLOAT_EQ(material.AlbedoB, kTints[role][2]) << "role " << role;
        EXPECT_FLOAT_EQ(material.Roughness, kRoughness[role])
            << "role " << role << " roughness drifted from the shipped untextured look";

        // Unbound: the palette IS the colour until a terrain authors a texture into the slot.
        EXPECT_EQ(material.AlbedoTex, kTerrainMaterialUnboundTexture) << "role " << role;
        EXPECT_FLOAT_EQ(material.Tiling, 1.0f) << "role " << role;
        // Every role carries procedural break-up; a zero scale flattens it to a constant tint,
        // which is the look the variation term exists to kill.
        EXPECT_GT(material.VariationScale, 0.0f) << "role " << role;
        EXPECT_GT(material.VariationStrength, 0.0f) << "role " << role;
    }
    // The grass role is a turf green: the untextured ground of a meadow, under its blades and beyond
    // them, on a planet and on a terrain with no grass.
    const TerrainMaterialRecord& grass = kDefaultTerrainMaterials[0];
    EXPECT_GT(grass.AlbedoG, 1.4f * grass.AlbedoR) << "the grass role is not a green turf";
    EXPECT_GT(grass.AlbedoG, 1.4f * grass.AlbedoB) << "the grass role is not a green turf";
}

// The C++ <-> GLSL layout lock for the two structs the fragment reads every pixel
// (TerrainMaterialRecord/TerrainMaterialRecordData and CBTSurfaceParams/CBTSurfaceParamsData). No
// static_assert bridges C++ <-> GLSL, and a presence check cannot see a reorder, an insert or a
// scalar -> vecN change — all of which keep every name present while shifting every offset and
// corrupting every GPU read. So: parse the GLSL fields in declaration order, compute their std430
// offsets, and require name + type + offset + total size to match the C++ twin exactly.
TEST(CBTLayout, GlslSurfaceStructsMatchCppStd430)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(RENDERING_SHADER_INCLUDES_DIR)
    const std::string surfaceSrc =
        StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_surface.glsl"));
    ASSERT_FALSE(surfaceSrc.empty()) << "cannot read cbt_surface.glsl";
    // TerrainMaterialRecordData is declared in the shared albedo include, not in either surface —
    // both of them reach it by including that file, so that file is where its layout is locked.
    const std::string albedoIncludeSrc = StripLineComments(
        SlurpFile(std::string(RENDERING_SHADER_INCLUDES_DIR) + "/terrain_material_albedo.glsl"));
    ASSERT_FALSE(albedoIncludeSrc.empty()) << "cannot read terrain_material_albedo.glsl";
    const std::map<std::string, uint32_t> constants;
    std::map<std::string, Std430Layout> known;
    std::string err;

    auto checkFields = [](const char* glslName, const std::vector<GlslField>& parsed,
                          const Std430Layout& layout, const ExpectedField* expected, size_t count,
                          size_t cppSize) {
        ASSERT_EQ(parsed.size(), count)
            << glslName << " field COUNT drifted from its C++ twin (a field was added or removed)";
        for (size_t i = 0; i < count; ++i)
        {
            EXPECT_EQ(parsed[i].Name, std::string(expected[i].Name))
                << glslName << " field " << i << " is '" << parsed[i].Name << "', expected '"
                << expected[i].Name << "' — declaration ORDER drifted from the C++ twin";
            EXPECT_EQ(parsed[i].Type, std::string(expected[i].GlslType))
                << glslName << "." << expected[i].Name << " is declared '" << parsed[i].Type
                << "', expected '" << expected[i].GlslType << "'";
            EXPECT_EQ(parsed[i].ArrayLen, expected[i].ArrayLen)
                << glslName << "." << expected[i].Name << " array length drifted";
            EXPECT_EQ(static_cast<size_t>(layout.Offsets[i]), expected[i].Offset)
                << glslName << "." << expected[i].Name << " std430 offset is "
                << layout.Offsets[i] << ", C++ offsetof says " << expected[i].Offset;
        }
        EXPECT_EQ(static_cast<size_t>(layout.Size), cppSize)
            << glslName << " std430 size is " << layout.Size << ", sizeof(C++ twin) is " << cppSize;
    };

    // --- TerrainMaterialRecordData vs TerrainMaterialRecord. The material TABLE the fragment
    // indexes by slot ID. Same lock as above and for the same reason: the two padding floats are
    // exactly the fields a "harmless" cleanup deletes, and doing so shifts every UV phase read.
    const ExpectedField kRecordFields[] = {
        {"AlbedoR", "float", 1, offsetof(TerrainMaterialRecord, AlbedoR)},
        {"AlbedoG", "float", 1, offsetof(TerrainMaterialRecord, AlbedoG)},
        {"AlbedoB", "float", 1, offsetof(TerrainMaterialRecord, AlbedoB)},
        {"Tiling", "float", 1, offsetof(TerrainMaterialRecord, Tiling)},
        {"AlbedoTex", "uint", 1, offsetof(TerrainMaterialRecord, AlbedoTex)},
        {"NormalTex", "uint", 1, offsetof(TerrainMaterialRecord, NormalTex)},
        {"OrmTex", "uint", 1, offsetof(TerrainMaterialRecord, OrmTex)},
        {"Flags", "uint", 1, offsetof(TerrainMaterialRecord, Flags)},
        {"Roughness", "float", 1, offsetof(TerrainMaterialRecord, Roughness)},
        {"Ao", "float", 1, offsetof(TerrainMaterialRecord, Ao)},
        {"NormalStrength", "float", 1, offsetof(TerrainMaterialRecord, NormalStrength)},
        {"HexRotStrength", "float", 1, offsetof(TerrainMaterialRecord, HexRotStrength)},
        {"VariationStrength", "float", 1, offsetof(TerrainMaterialRecord, VariationStrength)},
        {"VariationHue", "float", 1, offsetof(TerrainMaterialRecord, VariationHue)},
        {"VariationScale", "float", 1, offsetof(TerrainMaterialRecord, VariationScale)},
        {"PlanarUVScaleX", "float", 1, offsetof(TerrainMaterialRecord, PlanarUVScaleX)},
        {"UVPhaseX", "float", 1, offsetof(TerrainMaterialRecord, UVPhaseX)},
        {"UVPhaseY", "float", 1, offsetof(TerrainMaterialRecord, UVPhaseY)},
        {"UVPhaseZ", "float", 1, offsetof(TerrainMaterialRecord, UVPhaseZ)},
        {"PlanarUVScaleZ", "float", 1, offsetof(TerrainMaterialRecord, PlanarUVScaleZ)},
    };
    std::vector<GlslField> recordFields;
    ASSERT_TRUE(ParseGlslStructFields(albedoIncludeSrc, "TerrainMaterialRecordData", constants,
                                      recordFields, err))
        << err;
    Std430Layout recordLayout;
    ASSERT_TRUE(ComputeStd430(recordFields, known, recordLayout, err)) << err;
    known["TerrainMaterialRecordData"] = recordLayout;

    checkFields("TerrainMaterialRecordData", recordFields, recordLayout, kRecordFields,
                std::size(kRecordFields), sizeof(TerrainMaterialRecord));

    // --- CBTSurfaceParamsData vs CBTSurfaceParams.
    const ExpectedField kSurfaceFields[] = {
        {"Radius", "float", 1, offsetof(CBTSurfaceParams, Radius)},
        {"ReliefAmplitude", "float", 1, offsetof(CBTSurfaceParams, ReliefAmplitude)},
        {"ReliefFrequency", "float", 1, offsetof(CBTSurfaceParams, ReliefFrequency)},
        {"ReliefOctaves", "uint", 1, offsetof(CBTSurfaceParams, ReliefOctaves)},
        {"DebugMode", "uint", 1, offsetof(CBTSurfaceParams, DebugMode)},
        {"AtlasBacked", "uint", 1, offsetof(CBTSurfaceParams, AtlasBacked)},
        {"AtlasDim", "uint", 1, offsetof(CBTSurfaceParams, AtlasDim)},
        {"AtlasSlotStride", "uint", 1, offsetof(CBTSurfaceParams, AtlasSlotStride)},
        {"AtlasSlotsPerRow", "uint", 1, offsetof(CBTSurfaceParams, AtlasSlotsPerRow)},
        {"AtlasTileRes", "uint", 1, offsetof(CBTSurfaceParams, AtlasTileRes)},
        {"AtlasTilesPerAxisX", "uint", 1, offsetof(CBTSurfaceParams, AtlasTilesPerAxisX)},
        {"AtlasTilesPerAxisZ", "uint", 1, offsetof(CBTSurfaceParams, AtlasTilesPerAxisZ)},
        {"AtlasCoarseDim", "uint", 1, offsetof(CBTSurfaceParams, AtlasCoarseDim)},
        {"AtlasSplatBindless", "uint", 1, offsetof(CBTSurfaceParams, AtlasSplatBindless)},
        {"AtlasNormalBindless", "uint", 1, offsetof(CBTSurfaceParams, AtlasNormalBindless)},
        {"AtlasSplatCoarseBindless", "uint", 1, offsetof(CBTSurfaceParams, AtlasSplatCoarseBindless)},
        {"AtlasNormalCoarseBindless", "uint", 1, offsetof(CBTSurfaceParams, AtlasNormalCoarseBindless)},
        {"AtlasGrassBindless", "uint", 1, offsetof(CBTSurfaceParams, AtlasGrassBindless)},
        {"AtlasGrassCoarseBindless", "uint", 1, offsetof(CBTSurfaceParams, AtlasGrassCoarseBindless)},
        {"AtlasColorBindless", "uint", 1, offsetof(CBTSurfaceParams, AtlasColorBindless)},
        {"AtlasColorCoarseBindless", "uint", 1, offsetof(CBTSurfaceParams, AtlasColorCoarseBindless)},
        {"PlanetPaged", "uint", 1, offsetof(CBTSurfaceParams, PlanetPaged)},
        {"SurfacePageBase", "uint", 1, offsetof(CBTSurfaceParams, SurfacePageBase)},
        {"SurfacePagedPlanes", "uint", 1, offsetof(CBTSurfaceParams, SurfacePagedPlanes)},
        {"PageAnchors", "ivec4", kCubeFaceCount6, offsetof(CBTSurfaceParams, PageAnchors)},
        {"PageEye", "vec4", 1, offsetof(CBTSurfaceParams, PageEye)},
        {"PageEyeRelative", "vec4", 1, offsetof(CBTSurfaceParams, PageEyeRelative)},
        {"PlanetCenter", "vec4", 1, offsetof(CBTSurfaceParams, PlanetCenter)},
    };
    std::vector<GlslField> surfaceFields;
    ASSERT_TRUE(
        ParseGlslStructFields(surfaceSrc, "CBTSurfaceParamsData", constants, surfaceFields, err))
        << err;
    Std430Layout surfaceLayout;
    ASSERT_TRUE(ComputeStd430(surfaceFields, known, surfaceLayout, err)) << err;

    checkFields("CBTSurfaceParamsData", surfaceFields, surfaceLayout, kSurfaceFields,
                std::size(kSurfaceFields), sizeof(CBTSurfaceParams));
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The seven shaders in TerrainParamsMirrorSources read the same TerrainGPUParams rows.
// Check the field order and offsets. A mismatch can compile but read another field's value.
TEST(CBTLayout, TerrainParamsEntryMirrorsAgreeAcrossEveryShader)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(TERRAIN_GRASS_SHADER_SOURCE_DIR) && \
    defined(RENDERING_SHADER_INCLUDES_DIR)
    const std::vector<MirrorSource> sources = TerrainParamsMirrorSources();

    const std::map<std::string, uint32_t> constants;
    std::vector<std::vector<GlslField>> parsed(sources.size());
    std::vector<Std430Layout> layouts(sources.size());

    for (size_t i = 0; i < sources.size(); ++i)
    {
        const std::string src = StripLineComments(SlurpFile(sources[i].Path));
        ASSERT_FALSE(src.empty()) << "cannot read " << sources[i].Path;
        std::string err;
        ASSERT_TRUE(ParseGlslStructFields(src, "TerrainParamsEntry", constants, parsed[i], err))
            << sources[i].Label << ": " << err;
        std::map<std::string, Std430Layout> known;
        ASSERT_TRUE(ComputeStd430(parsed[i], known, layouts[i], err))
            << sources[i].Label << ": " << err;
        ASSERT_FALSE(parsed[i].empty()) << sources[i].Label << " parsed no fields";
    }

    // The C++ twin anchors the whole set — otherwise every mirror could agree on being wrong.
    EXPECT_EQ(static_cast<size_t>(layouts[0].Size), sizeof(GameEngine::Terrain::TerrainGPUParams))
        << "TerrainParamsEntry std430 size drifted from sizeof(TerrainGPUParams)";

    // A handful of offsets pinned against offsetof, chosen as the fields the material work moves.
    // A pure pairwise check cannot see every mirror drifting together from C++.
    const ExpectedField kAnchors[] = {
        {"SplatmapBindless", "uint", 1, offsetof(GameEngine::Terrain::TerrainGPUParams, SplatmapBindless)},
        {"MaterialTiling", "float", 1, offsetof(GameEngine::Terrain::TerrainGPUParams, MaterialTiling)},
        {"LayerCount", "uint", 1, offsetof(GameEngine::Terrain::TerrainGPUParams, LayerCount)},
        {"LayerRole", "uint", 4, offsetof(GameEngine::Terrain::TerrainGPUParams, LayerRole)},
        {"GrassLayerIndex", "uint", 1, offsetof(GameEngine::Terrain::TerrainGPUParams, GrassLayerIndex)},
        {"GrassControlBindless", "uint", 1, offsetof(GameEngine::Terrain::TerrainGPUParams, GrassControlBindless)},
        {"ColorMapBindless", "uint", 1, offsetof(GameEngine::Terrain::TerrainGPUParams, ColorMapBindless)},
        {"GrassGroundTintHeight", "float", 1, offsetof(GameEngine::Terrain::TerrainGPUParams, GrassGroundTintHeight)},
        {"GrassInvLightBlendHeight", "float", 1,
         offsetof(GameEngine::Terrain::TerrainGPUParams, GrassInvLightBlendHeight)},
    };
    for (const auto& anchor : kAnchors)
    {
        bool found = false;
        for (size_t f = 0; f < parsed[0].size(); ++f)
        {
            if (parsed[0][f].Name != anchor.Name)
                continue;
            found = true;
            EXPECT_EQ(parsed[0][f].Type, std::string(anchor.GlslType)) << anchor.Name;
            EXPECT_EQ(parsed[0][f].ArrayLen, anchor.ArrayLen) << anchor.Name;
            EXPECT_EQ(static_cast<size_t>(layouts[0].Offsets[f]), anchor.Offset)
                << "TerrainParamsEntry." << anchor.Name << " std430 offset drifted from the C++ twin";
            break;
        }
        EXPECT_TRUE(found) << "TerrainParamsEntry." << anchor.Name << " is gone from cbt_terrain_params.glsl";
    }

    // Now the duplication itself: every mirror must match mirror 0 field for field.
    for (size_t i = 1; i < sources.size(); ++i)
    {
        ASSERT_EQ(parsed[i].size(), parsed[0].size())
            << sources[i].Label << " declares " << parsed[i].size()
            << " TerrainParamsEntry fields, " << sources[0].Label << " declares " << parsed[0].size()
            << " — a field was added or removed in one mirror only";
        for (size_t f = 0; f < parsed[0].size(); ++f)
        {
            EXPECT_EQ(parsed[i][f].Name, parsed[0][f].Name)
                << sources[i].Label << " field " << f << " is '" << parsed[i][f].Name
                << "', " << sources[0].Label << " has '" << parsed[0][f].Name
                << "' — declaration ORDER drifted between mirrors";
            EXPECT_EQ(parsed[i][f].Type, parsed[0][f].Type)
                << sources[i].Label << "." << parsed[0][f].Name << " type drifted";
            EXPECT_EQ(parsed[i][f].ArrayLen, parsed[0][f].ArrayLen)
                << sources[i].Label << "." << parsed[0][f].Name << " array length drifted";
            EXPECT_EQ(layouts[i].Offsets[f], layouts[0].Offsets[f])
                << sources[i].Label << "." << parsed[0][f].Name << " std430 offset drifted";
        }
        EXPECT_EQ(layouts[i].Size, layouts[0].Size)
            << sources[i].Label << " TerrainParamsEntry total size drifted";
    }
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR / TERRAIN_GRASS_SHADER_SOURCE_DIR not defined";
#endif
}

// The mirror list above is a hand-written enumeration, and an enumeration of a duplicated
// declaration is exactly the thing that goes quietly stale — the list shipped covering three of the
// four declarations that existed, so the compute mirror was unguarded while the test read as a
// complete lock. This rediscovers the set by scanning every shader under Engine/Modules and requires
// it to equal the guarded set, so a fifth mirror reds this test on the commit that adds it rather
// than corrupting grass placement on the commit that edits the struct.
TEST(CBTLayout, TerrainParamsEntryMirrorSetIsComplete)
{
#if defined(GE_ENGINE_MODULES_DIR) && defined(CBT_SHADER_SOURCE_DIR) && \
    defined(TERRAIN_GRASS_SHADER_SOURCE_DIR) && \
    defined(RENDERING_SHADER_INCLUDES_DIR)
    ASSERT_TRUE(std::filesystem::is_directory(std::filesystem::path{GE_ENGINE_MODULES_DIR}))
        << "cannot scan " << GE_ENGINE_MODULES_DIR;

    EXPECT_EQ(DiscoverGlslStructDeclarations("TerrainParamsEntry"),
              MirrorLabels(TerrainParamsMirrorSources()))
        << "the set of shaders declaring TerrainParamsEntry no longer matches the set the drift lock "
           "reads. Add the new file to TerrainParamsMirrorSources() (or delete the stale entry) — an "
           "unguarded mirror silently shifts every field past the next edit.";
#else
    GTEST_SKIP() << "GE_ENGINE_MODULES_DIR / shader source dirs not defined";
#endif
}

// TerrainMaterialRecordData is declared in BOTH terrain surfaces, reading one shared table. A
// drift here does not shift a neighbouring field the way TerrainParamsEntry does — it makes the
// grass read a different material's fields than the ground under it, which looks like a lighting
// or tinting bug rather than a layout bug.
TEST(CBTLayout, TerrainMaterialRecordMirrorsAgreeAcrossEveryShader)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(TERRAIN_GRASS_SHADER_SOURCE_DIR) && \
    defined(RENDERING_SHADER_INCLUDES_DIR)
    const std::vector<MirrorSource> sources = TerrainMaterialRecordMirrorSources();

    const std::map<std::string, uint32_t> constants;
    std::vector<std::vector<GlslField>> parsed(sources.size());
    std::vector<Std430Layout> layouts(sources.size());

    for (size_t i = 0; i < sources.size(); ++i)
    {
        const std::string src = StripLineComments(SlurpFile(sources[i].Path));
        ASSERT_FALSE(src.empty()) << "cannot read " << sources[i].Path;
        std::string err;
        ASSERT_TRUE(ParseGlslStructFields(src, "TerrainMaterialRecordData", constants, parsed[i], err))
            << sources[i].Label << ": " << err;
        std::map<std::string, Std430Layout> known;
        ASSERT_TRUE(ComputeStd430(parsed[i], known, layouts[i], err)) << sources[i].Label << ": " << err;
        ASSERT_FALSE(parsed[i].empty()) << sources[i].Label << " parsed no fields";
    }

    // The C++ twin anchors the set — otherwise every mirror could agree on being wrong. Field-level
    // agreement with C++ is GlslSurfaceStructsMatchCppStd430's job; this pins the size and the two
    // fields the read sites index by name.
    EXPECT_EQ(static_cast<size_t>(layouts[0].Size), sizeof(TerrainMaterialRecord))
        << "TerrainMaterialRecordData std430 size drifted from sizeof(TerrainMaterialRecord)";
    const ExpectedField kAnchors[] = {
        {"AlbedoTex", "uint", 1, offsetof(TerrainMaterialRecord, AlbedoTex)},
        {"Roughness", "float", 1, offsetof(TerrainMaterialRecord, Roughness)},
    };
    for (const auto& anchor : kAnchors)
    {
        bool found = false;
        for (size_t f = 0; f < parsed[0].size(); ++f)
        {
            if (parsed[0][f].Name != anchor.Name)
                continue;
            found = true;
            EXPECT_EQ(parsed[0][f].Type, std::string(anchor.GlslType)) << anchor.Name;
            EXPECT_EQ(static_cast<size_t>(layouts[0].Offsets[f]), anchor.Offset)
                << "TerrainMaterialRecordData." << anchor.Name << " std430 offset drifted from C++";
            break;
        }
        EXPECT_TRUE(found) << "TerrainMaterialRecordData." << anchor.Name
                           << " is gone from cbt_surface.glsl";
    }

    for (size_t i = 1; i < sources.size(); ++i)
    {
        ASSERT_EQ(parsed[i].size(), parsed[0].size())
            << sources[i].Label << " declares " << parsed[i].size()
            << " TerrainMaterialRecordData fields, " << sources[0].Label << " declares "
            << parsed[0].size() << " — a field was added or removed in one mirror only";
        for (size_t f = 0; f < parsed[0].size(); ++f)
        {
            EXPECT_EQ(parsed[i][f].Name, parsed[0][f].Name)
                << sources[i].Label << " field " << f << " is '" << parsed[i][f].Name << "', "
                << sources[0].Label << " has '" << parsed[0][f].Name
                << "' — declaration ORDER drifted between mirrors";
            EXPECT_EQ(parsed[i][f].Type, parsed[0][f].Type)
                << sources[i].Label << "." << parsed[0][f].Name << " type drifted";
            EXPECT_EQ(parsed[i][f].ArrayLen, parsed[0][f].ArrayLen)
                << sources[i].Label << "." << parsed[0][f].Name << " array length drifted";
            EXPECT_EQ(layouts[i].Offsets[f], layouts[0].Offsets[f])
                << sources[i].Label << "." << parsed[0][f].Name << " std430 offset drifted";
        }
        EXPECT_EQ(layouts[i].Size, layouts[0].Size)
            << sources[i].Label << " TerrainMaterialRecordData total size drifted";
    }
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR / TERRAIN_GRASS_SHADER_SOURCE_DIR not defined";
#endif
}

// The record's list needs its OWN rediscovery, not the params one: the two sets differ (the vertex
// modifier and the placement compute mirror the params but not the record), so a sweep for one
// says nothing about the other. Without this, a third surface mirroring the record would ship
// unguarded — the exact way the compute mirror of TerrainParamsEntry was missed.
TEST(CBTLayout, TerrainMaterialRecordMirrorSetIsComplete)
{
#if defined(GE_ENGINE_MODULES_DIR) && defined(CBT_SHADER_SOURCE_DIR) && \
    defined(TERRAIN_GRASS_SHADER_SOURCE_DIR) && \
    defined(RENDERING_SHADER_INCLUDES_DIR)
    ASSERT_TRUE(std::filesystem::is_directory(std::filesystem::path{GE_ENGINE_MODULES_DIR}))
        << "cannot scan " << GE_ENGINE_MODULES_DIR;

    EXPECT_EQ(DiscoverGlslStructDeclarations("TerrainMaterialRecordData"),
              MirrorLabels(TerrainMaterialRecordMirrorSources()))
        << "the set of shaders declaring TerrainMaterialRecordData no longer matches the set the "
           "drift lock reads. Add the new file to TerrainMaterialRecordMirrorSources() (or delete "
           "the stale entry) — an unguarded mirror reads another material's fields.";
#else
    GTEST_SKIP() << "GE_ENGINE_MODULES_DIR / shader source dirs not defined";
#endif
}

TEST(CBTLayout, PoolAndBaseDepth)
{
    EXPECT_EQ(kDefaultBisectorPoolSize, 1048576u); // 2^20 (1M pool bump)
    EXPECT_EQ(kDefaultBaseDepth, 1u);             // log2(2 twin triangles)
    EXPECT_EQ(kRootHalfedgeCount, 2u);
    EXPECT_EQ(kComputeWorkgroupSize, 64u);
    EXPECT_EQ(kCBTBindingCount, 14u);            // SoA storage buffers
    EXPECT_EQ(kCBTFrameParamsBinding, 14u);      // C4 params UBO
    EXPECT_EQ(kCBTHeightTextureBinding, 15u);    // C4 height sampler
    EXPECT_EQ(kCBTAtlasRowsBinding, 17u);       // Phase E: atlas indirection SSBO
    EXPECT_EQ(kCBTAtlasHeightBinding, 18u);      // Phase E: atlas height texture ring
    EXPECT_EQ(kCBTAtlasCoarseBinding, 19u);      // Risk 3: out-of-window coarse height field ring
    EXPECT_EQ(kCBTPageTableBinding, 22u);        // paged height resolve: page table SSBO ring
    EXPECT_EQ(kCBTPageCacheBinding, 23u);        // paged height resolve: page cache texture ring
    EXPECT_EQ(kCBTHeightChainBinding, 24u);      // the draw's prefiltered height chain
    EXPECT_EQ(kCBTNormalChainBinding, 25u);      // the far-field normal chain's mips (storage views)
    EXPECT_EQ(kCBTDescriptorBindingCount, 26u);
}

// The height-range buffer's constants are hand-mirrored between CBTLayout.h and cbt_layout.glsl (the
// CPU sizes the buffer and the build dispatches, the kernels address it): the pyramid's entries, first
// level and header, and the first words of the differences and of the planes. Parse the GLSL defines
// and lock them to the C++ constants.
TEST(CBTLayout, GlslHeightRangeConstantsMatchCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << "cannot open " << path;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();

    std::smatch match;
    const std::regex entries(R"(#define\s+CBT_HEIGHT_RANGE_ENTRIES\s+\(1u\s*<<\s*([0-9]+)\))");
    ASSERT_TRUE(std::regex_search(src, match, entries)) << "CBT_HEIGHT_RANGE_ENTRIES not found";
    EXPECT_EQ(1u << std::stoul(match[1].str()), kCBTHeightRangeEntries);
    const std::regex firstLevel(R"(#define\s+CBT_HEIGHT_RANGE_MAX_FIRST_LEVEL\s+([0-9]+)u)");
    ASSERT_TRUE(std::regex_search(src, match, firstLevel)) << "CBT_HEIGHT_RANGE_MAX_FIRST_LEVEL not found";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(match[1].str())), kCBTHeightRangeMaxFirstLevel);
    const std::regex header(R"(#define\s+CBT_HEIGHT_RANGE_HEADER\s+([0-9]+)u)");
    ASSERT_TRUE(std::regex_search(src, match, header)) << "CBT_HEIGHT_RANGE_HEADER not found";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(match[1].str())), kCBTHeightRangeHeaderWords);
    const std::regex differences(R"(#define\s+CBT_HEIGHT_DIFFERENCES_FIRST_WORD\s+([0-9]+)u)");
    ASSERT_TRUE(std::regex_search(src, match, differences)) << "CBT_HEIGHT_DIFFERENCES_FIRST_WORD not found";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(match[1].str())), kCBTHeightDifferencesFirstWord);
    const std::regex planes(R"(#define\s+CBT_HEIGHT_PLANE_FIRST_WORD\s+([0-9]+)u)");
    ASSERT_TRUE(std::regex_search(src, match, planes)) << "CBT_HEIGHT_PLANE_FIRST_WORD not found";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(match[1].str())), kCBTHeightPlaneFirstWord);
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The planar split reads every unified terrain's box from the height-range pyramid and its drawn range
// from the chain levels' ranges, so every lattice size a unified terrain can bind (up to 8193 samples a
// side; larger terrains page) has a pyramid, and its chain levels' ranges fit kCBTHeightChainRangeEntries.
TEST(CBTLayout, EveryUnifiedLatticeHasAPyramidAndChainRanges)
{
    uint32_t missing = 0;
    uint32_t chainless = 0;
    for (uint32_t cells = 1u; cells <= 8192u; ++cells)
        for (const uint32_t cellsY : {cells, (cells + 1u) / 2u, (cells + 3u) / 4u})
        {
            const uint32_t first = CBTHeightRangeFirstLevel(cells, cellsY);
            missing += first == 0u ? 1u : 0u;
            if (first == 0u)
                continue;
            const uint32_t top = std::max(CBTHeightRangeTopLevel(cells, cellsY), first);
            const uint32_t chainTop = CBTHeightChainTopLevel(cells + 1u, cellsY + 1u);
            chainless += CBTHeightChainRangeLevels(cells + 1u, cellsY + 1u) != std::min(chainTop, top) ? 1u : 0u;
        }
    EXPECT_EQ(missing, 0u) << "a unified lattice without a pyramid splits by the projected-area metric";
    EXPECT_EQ(chainless, 0u) << "a unified lattice whose chain ranges do not fit vetoes on the level-0 range";
}

// The draw's prefiltered height chain is addressed on both sides: the CPU sizes the buffer and the
// build regions (CBTLayout.h), the kernels and the vertex modifier read it (cbt_height_chain.glsl), and
// the vertex modifier reads the level rule from a uniform the CPU writes (CBTDrawLevelParams). Lock
// the two constants, the addressing at a lattice that exercises every rounding, and the uniform's
// layout. A drift here is a far field drawn from the wrong samples, not a crash.
TEST(CBTLayout, GlslHeightChainMirrorsCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string chainSrc = StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_height_chain.glsl"));
    ASSERT_FALSE(chainSrc.empty()) << "cannot read cbt_height_chain.glsl";
    std::smatch m;
    ASSERT_TRUE(std::regex_search(chainSrc, m, std::regex(R"(const\s+uint\s+CBT_CHAIN_HEADER_WORDS\s*=\s*([0-9]+)u\s*;)")));
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kCBTHeightChainHeaderWords);
    ASSERT_TRUE(std::regex_search(chainSrc, m, std::regex(R"(const\s+uint\s+CBT_CHAIN_MAX_LEVEL\s*=\s*([0-9]+)u\s*;)")));
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kCBTHeightChainMaxLevel);

    // 577 x 1025 (T576 by R3): odd axes of different depth, so the two axes reach the top apart.
    EXPECT_EQ(CBTHeightChainSamples(577u, 1u), 289u);
    EXPECT_EQ(CBTHeightChainSamples(1024u, 1u), 513u); // an even axis keeps its last sample clamped
    EXPECT_EQ(CBTHeightChainTopLevel(577u, 1025u), 10u);
    EXPECT_EQ(CBTHeightChainLevelWord(577u, 1025u, 1u), kCBTHeightChainHeaderWords);
    EXPECT_EQ(CBTHeightChainLevelWord(577u, 1025u, 2u), kCBTHeightChainHeaderWords + 289u * 513u);

    const std::string layoutSrc = StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_draw_level.glsl"));
    ASSERT_FALSE(layoutSrc.empty()) << "cannot read cbt_draw_level.glsl";
    const std::string computeSrc = StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl"));
    ASSERT_TRUE(std::regex_search(computeSrc, m, std::regex(R"(#define\s+CBT_NORMAL_CHAIN_MAX_MIPS\s+([0-9]+))")));
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kCBTNormalChainMaxMips);
    std::vector<GlslField> fields;
    std::string err;
    ASSERT_TRUE(ParseGlslStructFields(layoutSrc, "CBTDrawLevelParamsData", {}, fields, err)) << err;
    Std430Layout layout;
    ASSERT_TRUE(ComputeStd430(fields, {}, layout, err)) << err;
    ASSERT_EQ(fields.size(), 5u);
    EXPECT_EQ(fields[0].Type, "vec4");
    EXPECT_EQ(fields[1].Type, "vec4");
    EXPECT_EQ(fields[2].Type, "uvec4");
    EXPECT_EQ(fields[3].Type, "vec4");
    EXPECT_EQ(fields[4].Type, "vec4");
    EXPECT_EQ(static_cast<size_t>(layout.Offsets[0]), offsetof(CBTDrawLevelParams, Eye));
    EXPECT_EQ(static_cast<size_t>(layout.Offsets[1]), offsetof(CBTDrawLevelParams, Height));
    EXPECT_EQ(static_cast<size_t>(layout.Offsets[2]), offsetof(CBTDrawLevelParams, Lattice));
    EXPECT_EQ(static_cast<size_t>(layout.Offsets[3]), offsetof(CBTDrawLevelParams, SurfaceExtent));
    EXPECT_EQ(static_cast<size_t>(layout.Offsets[4]), offsetof(CBTDrawLevelParams, FarDraw));
    EXPECT_EQ(static_cast<size_t>(layout.Size), sizeof(CBTDrawLevelParams));
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The paged height resolve's page-table layout is hand-mirrored between CBTLayout.h (TerrainECS packs
// the words, CBTResources sizes the ring), cbt_page.glsl (the word offsets every tap reads through) and
// cbt_layout.glsl (the ring lane). Lock the four.
TEST(CBTLayout, GlslPageTableConstantsMatchCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string src = SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_page.glsl") +
                            SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl");
    ASSERT_FALSE(src.empty()) << "cannot read cbt_page.glsl and cbt_layout.glsl";

    std::smatch m;
    const std::regex header(R"(#define\s+CBT_PAGE_HEADER_WORDS\s+([0-9]+)u)");
    ASSERT_TRUE(std::regex_search(src, m, header)) << "CBT_PAGE_HEADER_WORDS not found";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kCBTPageHeaderWords);
    const std::regex levels(R"(#define\s+CBT_PAGE_MAX_LEVELS\s+([0-9]+)u)");
    ASSERT_TRUE(std::regex_search(src, m, levels)) << "CBT_PAGE_MAX_LEVELS not found";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kCBTPageMaxLevels);
    const std::regex fades(R"(#define\s+CBT_PAGE_FADE_OFFSET\s+\(CBT_PAGE_HEADER_WORDS\s*\+\s*([0-9]+)u\s*\*\s*CBT_PAGE_MAX_LEVELS\))");
    ASSERT_TRUE(std::regex_search(src, m, fades)) << "CBT_PAGE_FADE_OFFSET not found";
    EXPECT_EQ(kCBTPageHeaderWords + static_cast<uint32_t>(std::stoul(m[1].str())) * kCBTPageMaxLevels,
              kCBTPageFadeOffsetWords);
    const std::regex lane(R"(#define\s+CBT_PAGE_RING_BASE_LANE\s+([0-9]+))");
    ASSERT_TRUE(std::regex_search(src, m, lane)) << "CBT_PAGE_RING_BASE_LANE not found";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kCBTPageRingBaseLane);
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The atlas window side (tiles per axis of the indirection rows) is hand-mirrored between the C++
// kAtlasWindowTilesPerAxis and the GLSL CBT_ATLAS_WINDOW_TILES_PER_AXIS in cbt_atlas.glsl. No
// static_assert bridges C++ and GLSL, so parse the GLSL literal and lock it to the C++ constant.
TEST(CBTLayout, GlslAtlasWindowMatchesCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_atlas.glsl";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << "cannot open " << path;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();

    std::smatch m;
    const std::regex re(R"(const\s+uint\s+CBT_ATLAS_WINDOW_TILES_PER_AXIS\s*=\s*([0-9]+)u?\s*;)");
    ASSERT_TRUE(std::regex_search(src, m, re))
        << "CBT_ATLAS_WINDOW_TILES_PER_AXIS not found in cbt_atlas.glsl";
    const uint32_t glslValue = static_cast<uint32_t>(std::stoul(m[1].str()));
    EXPECT_EQ(glslValue, kAtlasWindowTilesPerAxis)
        << "cbt_atlas.glsl CBT_ATLAS_WINDOW_TILES_PER_AXIS (" << glslValue
        << ") != C++ kAtlasWindowTilesPerAxis (" << kAtlasWindowTilesPerAxis << ")";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The reduce's split level is a C++ constant (its fit is asserted in CBTLayout.h) and a kernel
// constant; they must agree.
TEST(CBTLayout, GlslSumTreeSharedDepthMatchesCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string kernelPath = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_kernels.comp";
    std::ifstream file(kernelPath);
    ASSERT_TRUE(file.is_open()) << "cannot open " << kernelPath;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();
    std::smatch m;
    const std::regex re(R"(const\s+uint\s+CBT_SUMTREE_SHARED_DEPTH\s*=\s*([0-9]+)u?\s*;)");
    ASSERT_TRUE(std::regex_search(src, m, re)) << "CBT_SUMTREE_SHARED_DEPTH not found in cbt_kernels.comp";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kSumTreeSharedDepth);
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// Locks the text of the pool-pressure gate in Kernel_Reset, its one reader of pc.poolPressure and its place outside
// every preprocessor arm, which CBTRenderFeature::ArmsPoolPressure restates for both heap arms. The CPU side that
// fills the push constant is not locked here.
TEST(CBTLayout, KernelPoolPressureGateMatchesArmsPoolPressure)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string src = StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_kernels.comp"));
    ASSERT_FALSE(src.empty()) << "cannot read cbt_kernels.comp";
    const std::regex reader(R"(pc\.poolPressure\b)");
    const auto readers = std::distance(std::sregex_iterator(src.begin(), src.end(), reader), std::sregex_iterator());
    EXPECT_EQ(readers, 1) << "a second kernel reads pc.poolPressure: update CBTRenderFeature::ArmsPoolPressure";
    const std::regex gate(R"(if\s*\(\s*pc\.poolPressure\s*!=\s*0u\s*&&\s*pc\.domainMode\s*!=\s*CBT_DOMAIN_SPHERICAL\s*&&)"
                          R"(\s*pc\.classifyMode\s*==\s*CBT_CLASSIFY_SCREEN_SPACE\s*\))");
    std::smatch gateMatch;
    ASSERT_TRUE(std::regex_search(src, gateMatch, gate))
        << "the pool-pressure gate of Kernel_Reset changed: update CBTRenderFeature::ArmsPoolPressure to match";
    const size_t resetBegin = src.find("void Kernel_Reset()");
    ASSERT_NE(resetBegin, std::string::npos) << "Kernel_Reset not found in cbt_kernels.comp";
    const auto gateBegin = static_cast<size_t>(gateMatch.position(0));
    ASSERT_LT(resetBegin, gateBegin) << "the pool-pressure gate is not inside Kernel_Reset";
    const std::regex arm(R"((^|\n)\s*#\s*(if|ifdef|ifndef|elif|else)\b)");
    EXPECT_FALSE(std::regex_search(src.substr(resetBegin, gateBegin - resetBegin), arm))
        << "the pool-pressure gate sits in a preprocessor arm, so one heap arm can skip the controller";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The decode-precision cap is single-sourced: kMaxDecodeSubdiv (CBTLayout.h) drives both host
// clamp sites (TerrainProvisioning) and mirrors the shader guard CBT_MAX_NUM_SUBDIV in
// cbt_layout.glsl (used by Kernel_VertexEval's `numSubdiv > CBT_MAX_NUM_SUBDIV` return). No
// static_assert can bridge C++ <-> GLSL, so parse the GLSL literal and lock it to the C++
// constant — a future edit to one without the other fails
// here, which would silently desync the host derivation from the on-GPU decode ceiling.
TEST(CBTLayout, GlslMaxDecodeSubdivMatchesCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string layoutPath = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl";
    std::ifstream file(layoutPath);
    ASSERT_TRUE(file.is_open()) << "cannot open " << layoutPath;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();

    std::smatch m;
    const std::regex re(R"(const\s+uint\s+CBT_MAX_NUM_SUBDIV\s*=\s*([0-9]+)u?\s*;)");
    ASSERT_TRUE(std::regex_search(src, m, re)) << "CBT_MAX_NUM_SUBDIV not found in cbt_layout.glsl";
    const uint32_t glslValue = static_cast<uint32_t>(std::stoul(m[1].str()));
    EXPECT_EQ(glslValue, kMaxDecodeSubdiv)
        << "cbt_layout.glsl CBT_MAX_NUM_SUBDIV (" << glslValue << ") != C++ kMaxDecodeSubdiv ("
        << kMaxDecodeSubdiv << ") — the decode depth cap drifted out of lockstep";

    // The kernel guard selects its cap from the two named constants by domain (the sphere takes
    // CBT_DEEP_NUM_SUBDIV on the wide arm), never from a literal, so a cap change cannot leave a
    // stale return in Kernel_VertexEval.
    const std::string kernelPath = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_kernels.comp";
    std::ifstream kfile(kernelPath);
    ASSERT_TRUE(kfile.is_open()) << "cannot open " << kernelPath;
    std::stringstream kss;
    kss << kfile.rdbuf();
    EXPECT_NE(kss.str().find("CBT_DEEP_NUM_SUBDIV : CBT_MAX_NUM_SUBDIV_EFFECTIVE"),
              std::string::npos)
        << "Kernel_VertexEval must select its decode cap from the two named constants "
           "(TerrainProvisioning SubdivCapFor mirror), not a literal";
    EXPECT_NE(kss.str().find("numSubdiv > decodeCap"), std::string::npos)
        << "Kernel_VertexEval must gate on the selected decodeCap";

    // The narrow-heap arm's cap is the u32 heap's own ceiling, not a preference: a drift
    // between it and the host clamp lets Classify grow a bisector past the depth its heap
    // ID can represent, and the decode then reads a truncated ID. Same lock, same reason.
    const std::regex heap32Re(
        R"(const\s+uint\s+CBT_MAX_NUM_SUBDIV_EFFECTIVE\s*=\s*([0-9]+)u?\s*;)");
    ASSERT_TRUE(std::regex_search(src, m, heap32Re))
        << "CBT_MAX_NUM_SUBDIV_EFFECTIVE not found in cbt_layout.glsl";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kHeap32DecodeSubdiv)
        << "cbt_layout.glsl's narrow-arm CBT_MAX_NUM_SUBDIV_EFFECTIVE != C++ "
           "kHeap32DecodeSubdiv — the narrow decode cap drifted out of lockstep";
    // A u32 heap ID holds depth = baseDepth + numSubdiv below 32, and the walk's
    // scale = 1 << numSubdiv must stay inside a signed 32-bit integer.
    EXPECT_LT(kSphereBaseDepth + kHeap32DecodeSubdiv, 32u)
        << "kHeap32DecodeSubdiv exceeds what a u32 heap ID can carry at the deepest base mesh";
    EXPECT_LT(kHeap32DecodeSubdiv, 31u)
        << "kHeap32DecodeSubdiv overflows the narrow arm's signed barycentric scale";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The dispatch-clamp contract is hand-mirrored: kWQDispatchClampCounter (CBTLayout.h)
// <-> CBT_WQ_DISPATCH_CLAMP_COUNTER (cbt_layout.glsl), and both GPU-written dispatch-arg
// writers (Kernel_Reset, Kernel_PrepareIndirect) must route through the bounded helper.
// Parse the GLSL and lock it to the C++ constant so a
// future kernel edit cannot silently bypass the bound or desync the telemetry slot the
// readback tests assert on.
// The planar merge-metric suite hand-mirrors these shader constants to predict the GPU's
// split/merge decisions; a silent drift lands inside its rounding-tolerance band instead of
// producing loud disagreements, so the values are locked here at the source.
TEST(CBTLayout, GlslPlanarMetricConstantsMirrorCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    auto slurp = [](const std::string& path, std::string& out) {
        std::ifstream f(path);
        if (!f.is_open())
            return false;
        std::stringstream ss;
        ss << f.rdbuf();
        out = ss.str();
        return true;
    };

    std::string kernels;
    ASSERT_TRUE(slurp(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_kernels.comp", kernels));
    std::string layout;
    ASSERT_TRUE(slurp(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl", layout));

    auto lockFloat = [](const std::string& src, const char* name, float expected) {
        const std::regex re(std::string(R"(const\s+float\s+)") + name +
                            R"(\s*=\s*([0-9]*\.?[0-9]+)\s*;)");
        std::smatch m;
        ASSERT_TRUE(std::regex_search(src, m, re)) << name << " not found in shader source";
        EXPECT_FLOAT_EQ(std::stof(m[1].str()), expected)
            << name << " drifted out of lockstep with the merge-metric suite's CPU mirror";
    };

    lockFloat(kernels, "CBT_SPLIT_NDC_MARGIN", 1.1f);
    lockFloat(kernels, "CBT_KEEP_RAMP", 0.30f);
    lockFloat(kernels, "CBT_LEB_PARENT_EDGE_SCALE", 1.41421356f);
    lockFloat(layout, "CBT_NEAR_BIAS_CONTENTION_LO", 0.50f);
    lockFloat(layout, "CBT_NEAR_BIAS_CONTENTION_HI", 0.90f);
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

TEST(CBTLayout, GlslDispatchClampMirrorsCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    auto slurp = [](const std::string& path, std::string& out) {
        std::ifstream f(path);
        if (!f.is_open())
            return false;
        std::stringstream ss;
        ss << f.rdbuf();
        out = ss.str();
        return true;
    };

    std::string layout;
    ASSERT_TRUE(slurp(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl", layout));
    std::smatch m;
    const std::regex slotRe(R"(const\s+uint\s+CBT_WQ_DISPATCH_CLAMP_COUNTER\s*=\s*([0-9]+)u?\s*;)");
    ASSERT_TRUE(std::regex_search(layout, m, slotRe))
        << "CBT_WQ_DISPATCH_CLAMP_COUNTER not found in cbt_layout.glsl";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kWQDispatchClampCounter)
        << "the clamp telemetry slot drifted out of lockstep with kWQDispatchClampCounter";

    std::string kernels;
    ASSERT_TRUE(slurp(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_kernels.comp", kernels));
    // The definition plus at least the two writer call sites (Kernel_Reset,
    // Kernel_PrepareIndirect) — a writer that stops routing through the helper
    // regains an unbounded dispatch width.
    size_t occurrences = 0;
    for (size_t pos = kernels.find("CBT_BoundedDispatchGroups("); pos != std::string::npos;
         pos = kernels.find("CBT_BoundedDispatchGroups(", pos + 1))
        ++occurrences;
    EXPECT_GE(occurrences, 3u)
        << "expected the CBT_BoundedDispatchGroups definition plus call sites in Kernel_Reset "
           "and Kernel_PrepareIndirect; a dispatch-arg writer bypasses the bound";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The two planar pool controllers Kernel_Reset steps are hand-mirrored. The pool-pressure controller:
// the work-queue slot it keeps its step in and the octave divisor (CBTLayout.h <-> cbt_layout.glsl),
// and its two occupancy marks, which are not new numbers but the engine's existing saturation and
// pressure constants (kCBTSaturatedOccupancy, kOffFrustumKeepOcc). The off-frustum keep step: its
// slot (CBTLayout.h) and its band schedule (CBTDemandTuning.h). Each drifts silently in its own way:
// a slot drift makes the host readback and Kernel_Classify read different words (or the two
// controllers share one), an octave drift makes get_terrain_stats report a pressureScale the kernel
// never applied, a mark drift moves the controller's band away from the band the rest of the demand
// shaping assumes, and a schedule drift makes the band the kernel applies differ from the one the
// tests reason about. Parse the GLSL and lock all of them to the C++ (the GlslDispatchClampMirrorsCpp
// pattern).
TEST(CBTLayout, GlslPressureConstantsMirrorCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    std::ifstream file(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl");
    ASSERT_TRUE(file.is_open()) << "cannot open cbt_layout.glsl";
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string layout = ss.str();

    auto lockUint = [&layout](const char* name, uint32_t expected) {
        const std::regex re(std::string(R"(const\s+uint\s+)") + name + R"(\s*=\s*([0-9]+)u?\s*;)");
        std::smatch m;
        ASSERT_TRUE(std::regex_search(layout, m, re)) << name << " not found in cbt_layout.glsl";
        EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), expected)
            << name << " drifted out of lockstep with its CBTLayout.h mirror";
    };
    auto lockInt = [&layout](const char* name, int32_t expected) {
        const std::regex re(std::string(R"(const\s+int\s+)") + name + R"(\s*=\s*(-?[0-9]+)\s*;)");
        std::smatch m;
        ASSERT_TRUE(std::regex_search(layout, m, re)) << name << " not found in cbt_layout.glsl";
        EXPECT_EQ(static_cast<int32_t>(std::stol(m[1].str())), expected)
            << name << " drifted out of lockstep with its CBTLayout.h mirror";
    };
    auto lockFloat = [&layout](const char* name, double expected) {
        const std::regex re(std::string(R"(const\s+float\s+)") + name +
                            R"(\s*=\s*([0-9]*\.?[0-9]+)\s*;)");
        std::smatch m;
        ASSERT_TRUE(std::regex_search(layout, m, re)) << name << " not found in cbt_layout.glsl";
        EXPECT_FLOAT_EQ(std::stof(m[1].str()), static_cast<float>(expected))
            << name << " drifted off the C++ constant it mirrors";
    };

    lockUint("CBT_WQ_PRESSURE_STEP", kWQPressureStep);
    lockUint("CBT_PRESSURE_STEPS_PER_OCTAVE", kPressureStepsPerOctave);
    lockFloat("CBT_PRESSURE_FULL_OCC", kCBTSaturatedOccupancy);
    lockFloat("CBT_PRESSURE_RECOVER_OCC", static_cast<double>(kOffFrustumKeepOcc));

    lockUint("CBT_WQ_OFF_FRUSTUM_KEEP_STEP", kWQOffFrustumKeepStep);
    lockUint("CBT_OFF_FRUSTUM_KEEP_STEPS", kOffFrustumKeepSteps);
    lockUint("CBT_OFF_FRUSTUM_KEEP_STEPS_PER_OCTAVE", kOffFrustumKeepStepsPerOctave);
    lockUint("CBT_OFF_FRUSTUM_KEEP_SATURATED_STRIDE", kOffFrustumKeepSaturatedStride);
    lockFloat("CBT_OFF_FRUSTUM_KEEP_WIDEST_NDC", static_cast<double>(kOffFrustumKeepWidestNdc));

    // Both steps live in the counter block the host reads back in one copy; a slot beyond it would
    // leave the stats reading whatever the payload lanes hold.
    EXPECT_LT(kWQPressureStep, kWQCounterSlots)
        << "the pressure step slot sits outside the counter block the readback copies";
    EXPECT_LT(kWQOffFrustumKeepStep, kWQCounterSlots)
        << "the keep step slot sits outside the counter block the readback copies";
    EXPECT_NE(kWQOffFrustumKeepStep, kWQPressureStep) << "the two controllers would share one word";

    // The rest rule's latched live count, and the counter block's end both sides size by.
    lockUint("CBT_WQ_REST_LIVE_COUNT", kWQRestLiveCount);
    lockUint("CBT_REST_LATCH_DEADBAND_DIVISOR", kRestLatchDeadbandDivisor);
    lockUint("CBT_WQ_COUNTER_SLOTS", kWQCounterSlots);
    EXPECT_LT(kWQRestLiveCount, kWQCounterSlots)
        << "the latched rest live count sits outside the counter block";
    lockUint("CBT_WQ_OFF_FRUSTUM_KEEP_FLOOR", kWQOffFrustumKeepFloor);
    EXPECT_LT(kWQOffFrustumKeepFloor, kWQCounterSlots) << "the rest keep floor sits outside the counter block";
    lockInt("CBT_KEEP_FLOOR_ARRIVING", kKeepFloorArriving);
    lockInt("CBT_KEEP_FLOOR_PROBING", kKeepFloorProbing);
    EXPECT_LT(kKeepFloorProbing, 0) << "a rest phase must not read as a floor";
    EXPECT_LT(kKeepFloorArriving, 0) << "a rest phase must not read as a floor";
    EXPECT_NE(kKeepFloorArriving, kKeepFloorProbing) << "the two rest phases must read apart";
    lockUint("CBT_WQ_MERGE_CANDIDATE_COUNTER", kWQMergeCandidateCounter);
    EXPECT_LT(kWQMergeCandidateCounter, kWQCounterSlots) << "the merge candidate count sits outside the counter block";
    lockUint("CBT_WQ_KEEP_PROBE_BASE", kWQKeepProbeBase);
    lockUint("CBT_WQ_KEEP_FAILED_STEP", kWQKeepFailedStep);
    lockUint("CBT_WQ_KEEP_FAILED_ADDED", kWQKeepFailedAdded);
    lockUint("CBT_KEEP_RETRY_MARGIN_DIVISOR", kKeepRetryMarginDivisor);
    EXPECT_LT(kWQKeepFailedAdded, kWQCounterSlots) << "the failed-probe memory sits outside the counter block";
    lockUint("CBT_WQ_SPLIT_ADMIT_BINS", kWQSplitAdmitBins);
    EXPECT_LT(kWQSplitAdmitBins, kWQCounterSlots) << "the admitted bin count sits outside the counter block";
    lockUint("CBT_WQ_SPLIT_REFUSED_NEED", kWQSplitRefusedNeed);
    EXPECT_LT(kWQSplitRefusedNeed, kWQCounterSlots) << "the refused split need sits outside the counter block";
    lockUint("CBT_WQ_REST_LATCH_PREVIOUS", kWQRestLatchPrevious);
    lockUint("CBT_WQ_REST_BRACKET_LOW", kWQRestBracketLow);
    lockUint("CBT_WQ_REST_BRACKET_HIGH", kWQRestBracketHigh);
    lockUint("CBT_WQ_REST_LATCH_TREE", kWQRestLatchTree);
    EXPECT_LT(kWQRestLatchTree, kWQCounterSlots) << "the rest latch's search sits outside the counter block";
    lockUint("CBT_SPLIT_ADMIT_LEVELS", kSplitAdmitLevels);
    lockUint("CBT_SPLIT_ADMIT_BUCKETS", kSplitAdmitBuckets);
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The validation counter slots are hand-mirrored: kValidation*Counter (CBTLayout.h) <->
// CBT_VALIDATION_*_COUNTER (cbt_layout.glsl). The host reads a counter BY SLOT INDEX out of the
// readback buffer, so a slot that drifts between the two makes every validation assertion read the
// wrong word — green tests over a broken invariant. Parse the GLSL and lock it to the C++ (the
// GlslDispatchClampMirrorsCpp pattern), and pin that Kernel_Reset zeroes every slot: an unzeroed
// counter accumulates across frames, so the first transient failure would never clear.
TEST(CBTLayout, GlslValidationCountersMatchCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    auto slurp = [](const std::string& path, std::string& out) {
        std::ifstream f(path);
        if (!f.is_open())
            return false;
        std::stringstream ss;
        ss << f.rdbuf();
        out = ss.str();
        return true;
    };

    std::string layout;
    ASSERT_TRUE(slurp(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl", layout));
    std::string kernels;
    ASSERT_TRUE(slurp(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_kernels.comp", kernels));

    const std::pair<const char*, uint32_t> slots[] = {
        {"CBT_VALIDATION_ERROR_COUNTER", kValidationErrorCounter},
        {"CBT_VALIDATION_BUDGET_COUNTER", kValidationBudgetCounter},
        {"CBT_VALIDATION_ZOMBIE_COUNTER", kValidationZombieCounter},
        {"CBT_VALIDATION_COMPACT_COUNTER", kValidationCompactCounter},
    };
    for (const auto& [name, cppValue] : slots)
    {
        std::smatch m;
        const std::regex re(std::string("const\\s+uint\\s+") + name + R"(\s*=\s*([0-9]+)u?\s*;)");
        ASSERT_TRUE(std::regex_search(layout, m, re)) << name << " not found in cbt_layout.glsl";
        EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), cppValue)
            << name << " drifted out of lockstep with its C++ mirror — the host reads validation "
                       "counters by slot index";
        EXPECT_NE(kernels.find(std::string("Validation[") + name + "] = 0u"), std::string::npos)
            << "Kernel_Reset must zero " << name << " every frame, or it accumulates across frames";
    }
    // The work words and Validate's stamps: Kernel_Reset clears them in one loop, locked below with its bounds.
    const std::pair<const char*, uint32_t> stamps[] = {
        {"CBT_VALIDATION_WORK_WORDS_BEGIN", kValidationWorkWordsBegin},
        {"CBT_VALIDATION_LIVE_DENOMINATOR", kValidationLiveDenominator},
        {"CBT_VALIDATION_CURRENT_LINK_ERRORS", kValidationCurrentLinkErrors},
        {"CBT_VALIDATION_RESET_PARITY", kValidationResetParity},
        {"CBT_VALIDATION_TAIL_PARITY", kValidationTailParity},
        {"CBT_VALIDATION_FIRST_FAILURE_DEPTHS", kValidationFirstFailureDepths},
        {"CBT_VALIDATION_FAILURE_SAMPLES", kValidationFailureSamples},
    };
    for (const auto& [name, cppValue] : stamps)
    {
        std::smatch m;
        const std::regex re(std::string("const\\s+uint\\s+") + name + R"(\s*=\s*([0-9]+)u?\s*;)");
        ASSERT_TRUE(std::regex_search(layout, m, re)) << name << " not found in cbt_layout.glsl";
        EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), cppValue)
            << name << " drifted out of lockstep with its C++ mirror";
        EXPECT_LT(cppValue, kValidationWords) << name << " sits outside the validation buffer";
    }
    std::smatch words;
    ASSERT_TRUE(std::regex_search(layout, words, std::regex(R"(const\s+uint\s+CBT_VALIDATION_WORDS\s*=\s*([0-9]+)u?\s*;)")))
        << "CBT_VALIDATION_WORDS not found in cbt_layout.glsl";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(words[1].str())), kValidationWords)
        << "CBT_VALIDATION_WORDS drifted out of lockstep with kValidationWords";
    EXPECT_EQ(kValidationWorkWordsBegin, kValidationCompactCounter + 1u)
        << "the work words must follow the four counters, or the clear loop skips a word";
    const std::regex clearLoop(
        R"(for\s*\(\s*uint\s+vw\s*=\s*CBT_VALIDATION_WORK_WORDS_BEGIN\s*;\s*vw\s*<\s*CBT_VALIDATION_WORDS\s*;)");
    EXPECT_TRUE(std::regex_search(kernels, clearLoop))
        << "Kernel_Reset must clear every word from CBT_VALIDATION_WORK_WORDS_BEGIN to CBT_VALIDATION_WORDS each "
           "update, or a stamp carries over to the next";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// S2a lockstep: the deep (sector, local) GLSL library must mirror the CPU authority.
//   * CBT_DEEP_NUM_SUBDIV (cbt_deep_decode.glsl) == DeepDecode::kDeepDecodeSubdiv.
//   * The GLSL CBTVertexData carries the 4 x uvec2 sector tail (struct parse, the
//     MaterialLayerPaletteContract pattern).
//   * The sector lane packers roundtrip (CPU twin), including negative components, and the
//     16-bit lane range covers Earth with >= 5x margin (the honest packing bound: the S2a
//     layout is 96B BECAUSE the sectors are 16-bit lanes — a full ivec3 tail would be 112B).
TEST(CBTLayout, GlslDeepDecodeMirrorsCpp)
{
    // Packing roundtrip incl. negatives and the range corners.
    for (const int32_t s : {0, 1, -1, 511, -512, 6223, -6223, 16384, -16384, 32767, -32768})
    {
        EXPECT_EQ(UnpackSectorLo(PackSectorPair(s, 12345)), s);
        EXPECT_EQ(UnpackSectorHi(PackSectorPair(-321, s)), s);
    }
    // Earth (R = 6.371e6 m) sector magnitude ~6223 — the 16-bit lane range (+/-32767) holds
    // >= 5x margin; the fp32 sector*1024 exactness bound (2^24 m -> +/-16384 sectors, the
    // engine-wide render-origin bound) is the tighter honest limit and still covers 2.6x Earth.
    EXPECT_GE(32767, 5 * 6223);
    EXPECT_GE(16384, 2 * 6223);

#if defined(CBT_SHADER_SOURCE_DIR)
    auto slurp = [](const std::string& path, std::string& out) {
        std::ifstream f(path);
        if (!f.is_open())
            return false;
        std::stringstream ss;
        ss << f.rdbuf();
        out = ss.str();
        return true;
    };
    std::string deep;
    ASSERT_TRUE(slurp(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_deep_decode.glsl", deep));
    std::smatch m;
    const std::regex capRe(R"(const\s+uint\s+CBT_DEEP_NUM_SUBDIV\s*=\s*([0-9]+)u?\s*;)");
    ASSERT_TRUE(std::regex_search(deep, m, capRe)) << "CBT_DEEP_NUM_SUBDIV not found";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), DeepDecode::kDeepDecodeSubdiv)
        << "cbt_deep_decode.glsl CBT_DEEP_NUM_SUBDIV drifted from DeepDecode::kDeepDecodeSubdiv";
    // The bit-parity contract's two shared conventions must stay present verbatim.
    EXPECT_NE(deep.find("floor(w.Hi * CBT_DEEP_INV_SECTOR + 0.5)"), std::string::npos)
        << "the shared floor(x + 0.5) sector tie convention left the GLSL twin";
    EXPECT_NE(deep.find("0x5F3759DFu"), std::string::npos)
        << "the shared deterministic rsqrt seed left the GLSL twin";

    std::string layout;
    ASSERT_TRUE(slurp(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl", layout));
    for (const char* field : {"uvec2 sector0;", "uvec2 sector1;", "uvec2 sector2;", "uvec2 deepTag;"})
        EXPECT_NE(layout.find(field), std::string::npos)
            << "cbt_layout.glsl CBTVertexData lost the S2a sector tail field: " << field;
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The shaders keep their own sector-size literals. Each one must equal Mathematics::kWorldSectorSize.
TEST(CBTLayout, GlslSectorConstantsMatchWorldSectorSize)
{
#if defined(CBT_SHADER_SOURCE_DIR) && defined(RENDERING_SHADER_INCLUDES_DIR)
    const std::string instanceSector = SlurpFile(std::string(RENDERING_SHADER_INCLUDES_DIR) + "/instance_sector.glsl");
    const std::string worldFrame = SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_world_frame.glsl");
    const std::string deep = SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_deep_decode.glsl");
    std::smatch match;
    const std::regex geRe(R"(const\s+float\s+GE_SECTOR_SIZE\s*=\s*([0-9.]+)\s*;)");
    ASSERT_TRUE(std::regex_search(instanceSector, match, geRe)) << "GE_SECTOR_SIZE not found in instance_sector.glsl";
    EXPECT_EQ(std::stod(match[1].str()), GameEngine::Mathematics::kWorldSectorSize);
    const std::regex geLog2Re(R"(const\s+int\s+GE_SECTOR_SIZE_LOG2\s*=\s*([0-9]+)\s*;)");
    ASSERT_TRUE(std::regex_search(instanceSector, match, geLog2Re))
        << "GE_SECTOR_SIZE_LOG2 not found in instance_sector.glsl";
    EXPECT_EQ(static_cast<double>(1 << std::stoi(match[1].str())), GameEngine::Mathematics::kWorldSectorSize);
    const std::regex cbtRe(R"(const\s+float\s+CBT_SECTOR_SIZE\s*=\s*([0-9.]+)\s*;)");
    ASSERT_TRUE(std::regex_search(worldFrame, match, cbtRe)) << "CBT_SECTOR_SIZE not found in cbt_world_frame.glsl";
    EXPECT_EQ(std::stod(match[1].str()), GameEngine::Mathematics::kWorldSectorSize);
    const std::regex invRe(R"(const\s+float\s+CBT_DEEP_INV_SECTOR\s*=\s*1\.0\s*/\s*([0-9.]+)\s*;)");
    ASSERT_TRUE(std::regex_search(deep, match, invRe)) << "CBT_DEEP_INV_SECTOR not found in cbt_deep_decode.glsl";
    EXPECT_EQ(std::stod(match[1].str()), GameEngine::Mathematics::kWorldSectorSize);
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR or RENDERING_SHADER_INCLUDES_DIR not defined";
#endif
}

// The GLSL near band of the planar store is the engine's near-origin frame (the C++ band is defined from it).
TEST(CBTLayout, GlslPlanarNearBandMatchesNearOriginFrame)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string worldFrame = SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_world_frame.glsl");
    std::smatch match;
    const std::regex bandRe(R"(const\s+float\s+CBT_PLANAR_NEAR_BAND\s*=\s*([0-9.]+)\s*;)");
    ASSERT_TRUE(std::regex_search(worldFrame, match, bandRe))
        << "CBT_PLANAR_NEAR_BAND not found in cbt_world_frame.glsl";
    EXPECT_EQ(std::stod(match[1].str()), GameEngine::Mathematics::kNearOriginFrameMeters);
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The corner of a planar terrain: a terrain whose lattice fits the near band keeps its 32-bit corner, so its record
// stays bit for bit; another takes the exact corner, the 32-bit corner plus the residual SetPlanarTerrainCorner
// stores. The exact corners here are not 32-bit values.
TEST(CBTLayout, PlanarTerrainCornerIsExactOutsideTheNearBand)
{
    struct Case
    {
        double ExactX;
        double ExactZ;
        float Size;
        bool InBand;
    };
    const Case cases[] = {{-500.3, 211.7, 1000.7f, true},
                          {-600000.0123, -600000.4567, 1200000.0f, false},
                          {299488.3125 + 0.0123, -150012.6875 - 0.0456, 1200000.0f, false},
                          {9000001.5, 15.251, 1001.0f, false}};
    for (const Case& c : cases)
    {
        CBTFrameParams params{};
        params.TerrainSize[0] = c.Size;
        params.TerrainSize[1] = c.Size;
        params.TerrainSize[3] = 12.5f;
        const float cornerX = static_cast<float>(c.ExactX);
        const float cornerZ = static_cast<float>(c.ExactZ);
        SetPlanarTerrainCorner(params, c.ExactX, c.ExactZ, cornerX, cornerZ);
        EXPECT_EQ(params.TerrainOrigin[0], cornerX);
        EXPECT_EQ(params.TerrainOrigin[1], cornerZ);
        EXPECT_EQ(params.TerrainCornerResidual.x, static_cast<float>(c.ExactX - static_cast<double>(cornerX)));
        EXPECT_EQ(params.TerrainCornerResidual.y, static_cast<float>(c.ExactZ - static_cast<double>(cornerZ)));
        EXPECT_EQ(params.TerrainCornerResidual.z, 0.0f);
        EXPECT_EQ(params.TerrainCornerResidual.w, 0.0f);
        const GameEngine::Mathematics::WorldPosition corner = PlanarTerrainCorner(params);
        EXPECT_EQ(corner.Y, 12.5);
        if (c.InBand)
        {
            EXPECT_EQ(corner.X, static_cast<double>(cornerX)) << "a terrain in the band left its 32-bit corner";
            EXPECT_EQ(corner.Z, static_cast<double>(cornerZ)) << "a terrain in the band left its 32-bit corner";
            continue;
        }
        // The residual is rounded once to 32 bits: the corner is exact to a 32-bit step of the residual.
        EXPECT_NEAR(corner.X, c.ExactX, 1.0e-7) << "corner X " << c.ExactX;
        EXPECT_NEAR(corner.Z, c.ExactZ, 1.0e-7) << "corner Z " << c.ExactZ;
        EXPECT_NE(corner.X, static_cast<double>(cornerX)) << "the case must have a residual";
    }
}

TEST(CBTLayout, U32SumTreeDerivation)
{
    // u32 leaf-word re-derivation (plan §6). Reference used P/64 (u64 words); we
    // use P/32, so leaf words and leaf nodes double.
    EXPECT_EQ(CBTBitfieldWords(kDefaultBisectorPoolSize), 32768u);
    EXPECT_EQ(CBTLeafNodeCount(kDefaultBisectorPoolSize), 32768u);
    EXPECT_EQ(CBTSumTreeWords(kDefaultBisectorPoolSize), CBTSumTreeNodeCount(kDefaultBisectorPoolSize));
    EXPECT_EQ(CBTSumTreeNodeCount(kDefaultBisectorPoolSize), 65535u); // 2*32768 - 1
    EXPECT_EQ(CBTLeafLevelOffset(kDefaultBisectorPoolSize), 32767u);
    EXPECT_EQ(CBTSumTreeDepth(kDefaultBisectorPoolSize), 15u); // log2(32768)
}

// Slot-diet round 2: the six logical work queues share THREE aliased physical payload lanes
// (their per-frame live spans are pairwise disjoint within each lane — the interval-graph
// 3-colouring proven at the CBTLayout.h definition). Lock the lane assignment: queues that share
// a lane resolve to the SAME offset, the three lanes are mutually distinct, and the buffer is
// 16 + 3*P words (was 16 + 6*P — the −12 B/slot diet). A regression that un-aliases a lane or
// re-overlaps two live spans changes these offsets and fails here.
TEST(CBTLayout, WorkQueuePayloadLanesAliasThreeLanes)
{
    const uint32_t p = kDefaultBisectorPoolSize;
    EXPECT_EQ(kWQLaneCount, 3u);

    // Lane 0: Split -> PropagateBisect -> Simplify (all alias offset base + 0*P).
    EXPECT_EQ(WQSplitQueueOffset(p), kWQCounterSlots + 0u * p);
    EXPECT_EQ(WQPropagateBisectQueueOffset(p), kWQCounterSlots + 0u * p);
    EXPECT_EQ(WQSimplifyQueueOffset(p), kWQCounterSlots + 0u * p);
    // Lane 1: SimplifyClass -> PropagateSimplify (alias base + 1*P).
    EXPECT_EQ(WQSimplifyClassQueueOffset(p), kWQCounterSlots + 1u * p);
    EXPECT_EQ(WQPropagateSimplifyQueueOffset(p), kWQCounterSlots + 1u * p);
    // Lane 2: Allocate (base + 2*P).
    EXPECT_EQ(WQAllocateQueueOffset(p), kWQCounterSlots + 2u * p);

    // The three lanes must be mutually distinct (aliasing within a lane, never across).
    EXPECT_NE(WQSplitQueueOffset(p), WQSimplifyClassQueueOffset(p));
    EXPECT_NE(WQSplitQueueOffset(p), WQAllocateQueueOffset(p));
    EXPECT_NE(WQSimplifyClassQueueOffset(p), WQAllocateQueueOffset(p));

    // The census follows the lanes, and the split admission bins follow the census.
    EXPECT_EQ(WQCensusOffset(p), kWQCounterSlots + 3u * p);
    EXPECT_EQ(WQSplitNeedOffset(p), kWQCounterSlots + 3u * p + kCensusWords);
    EXPECT_EQ(WQElementCount(p), kWQCounterSlots + 3u * p + kCensusWords + kSplitAdmitBinCount);
}

// The work-queue lane offsets are hand-mirrored between C++ (CBTLayout.h WQ*Offset) and GLSL
// (cbt_layout.glsl CBT_WQ_*_QUEUE). No static_assert bridges C++ <-> GLSL, so parse each GLSL
// lane multiplier and lock it to the C++ lane (the GlslAtlasWindowMatchesCpp pattern) — a future
// edit to one side without the other would silently mis-alias a queue and corrupt topology.
TEST(CBTLayout, GlslWorkQueueLanesMatchCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << "cannot open " << path;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();

    const uint32_t p = kDefaultBisectorPoolSize;
    auto glslLaneMultiplier = [&](const char* name) -> uint32_t {
        std::smatch m;
        const std::regex re(std::string("const\\s+uint\\s+") + name +
                            "\\s*=\\s*CBT_WQ_COUNTER_SLOTS\\s*\\+\\s*([0-9]+)u\\s*\\*\\s*CBT_POOL_SIZE");
        EXPECT_TRUE(std::regex_search(src, m, re)) << name << " not found in cbt_layout.glsl";
        return m.empty() ? 0xFFFFFFFFu : static_cast<uint32_t>(std::stoul(m[1].str()));
    };
    auto cppLane = [&](uint32_t offset) { return (offset - kWQCounterSlots) / p; };

    EXPECT_EQ(glslLaneMultiplier("CBT_WQ_SPLIT_QUEUE"), cppLane(WQSplitQueueOffset(p)));
    EXPECT_EQ(glslLaneMultiplier("CBT_WQ_PROPAGATE_BISECT_QUEUE"), cppLane(WQPropagateBisectQueueOffset(p)));
    EXPECT_EQ(glslLaneMultiplier("CBT_WQ_SIMPLIFY_QUEUE"), cppLane(WQSimplifyQueueOffset(p)));
    EXPECT_EQ(glslLaneMultiplier("CBT_WQ_SIMPLIFY_CLASS_QUEUE"), cppLane(WQSimplifyClassQueueOffset(p)));
    EXPECT_EQ(glslLaneMultiplier("CBT_WQ_PROPAGATE_SIMPLIFY_QUEUE"), cppLane(WQPropagateSimplifyQueueOffset(p)));
    EXPECT_EQ(glslLaneMultiplier("CBT_WQ_ALLOCATE_QUEUE"), cppLane(WQAllocateQueueOffset(p)));
    EXPECT_EQ(glslLaneMultiplier("CBT_WQ_CENSUS_BASE"), cppLane(WQCensusOffset(p)));
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The census constants of cbt_layout.glsl are hand copies of CBTLayout.h kCensus* and CBTCensusClass.
// A changed class index puts the GPU counts in the wrong CBTPoolCensus::OffViewByClass entry.
TEST(CBTLayout, GlslCensusMirrorsCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string src = StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl"));
    ASSERT_FALSE(src.empty()) << "cannot read cbt_layout.glsl";

    auto glslConstant = [&](const char* name) -> uint32_t {
        std::smatch m;
        const std::regex re(std::string("const\\s+uint\\s+") + name + "\\s*=\\s*([0-9]+)u\\s*;");
        EXPECT_TRUE(std::regex_search(src, m, re)) << name << " not found in cbt_layout.glsl";
        return m.empty() ? 0xFFFFFFFFu : static_cast<uint32_t>(std::stoul(m[1].str()));
    };
    auto cppClass = [](CBTCensusClass censusClass) { return static_cast<uint32_t>(censusClass); };

    EXPECT_EQ(glslConstant("CBT_CENSUS_LEVELS"), kCensusLevels);
    EXPECT_EQ(glslConstant("CBT_CENSUS_CLASS_COUNT"), kCensusClassCount);
    EXPECT_EQ(glslConstant("CBT_CENSUS_CLASS_MERGE_WANTED"), cppClass(CBTCensusClass::MergeWanted));
    EXPECT_EQ(glslConstant("CBT_CENSUS_CLASS_BEHIND_EYE"), cppClass(CBTCensusClass::BehindEye));
    EXPECT_EQ(glslConstant("CBT_CENSUS_CLASS_BESIDE_FRUSTUM"), cppClass(CBTCensusClass::BesideFrustum));
    EXPECT_EQ(glslConstant("CBT_CENSUS_CLASS_ACROSS_EYE_PLANE"), cppClass(CBTCensusClass::AcrossEyePlane));
    EXPECT_EQ(glslConstant("CBT_CENSUS_CLASS_IN_MARGIN_FRUSTUM"), cppClass(CBTCensusClass::InMarginFrustum));
    EXPECT_EQ(glslConstant("CBT_CENSUS_CLASS_BEHIND_HORIZON"), cppClass(CBTCensusClass::BehindHorizon));
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

TEST(CBTLayout, IndirectStreamLayout)
{
    EXPECT_EQ(kIndirectDispatchWords, 9u);   // uvec3 x3
    EXPECT_EQ(kIndirectDrawWords, 30u);      // 5-word VkDrawIndexedIndirectCommand x6
    EXPECT_EQ(kDrawStreamStride, 5u);
    EXPECT_EQ(IndirectDispatchSlotByteOffset(1), 12u);
    EXPECT_EQ(DrawStreamWordOffset(kDrawStreamVisible), 5u);
}

// The draw-stream SET. BisectorIndexation atomicAdds into one indexCount per stream and
// PrepareBisectorIndirect clamps every record, so both the count and the per-stream index are a
// GPU-side contract: the ALL record drives the live-set dispatch width, VISIBLE is the record the
// claiming view's draw consumes at its byte offset, MODIFIED feeds dispatch slot 2 and is the observable
// CBTScreenSpaceTests asserts the MODIFIED flag through, and cull views 1 to 3 draw records 3 to 5.
// Adding or dropping a stream renumbers every record offset in the shared indirect-draw buffer, so it
// fails here first.
TEST(CBTLayout, DrawStreamSet)
{
    EXPECT_EQ(kDrawStreamCount, 6u);
    EXPECT_EQ(kDrawStreamCullView1, 3u);
    EXPECT_EQ(CBTCullViewDrawStream(0u), kDrawStreamVisible);
    EXPECT_EQ(CBTCullViewDrawStream(kCBTMaxExtraCullViews), 5u);
    EXPECT_EQ(kDrawStreamAll, 0u);
    EXPECT_EQ(kDrawStreamVisible, 1u);
    EXPECT_EQ(kDrawStreamModified, 2u);
    EXPECT_EQ(kIndirectDrawWords, kDrawStreamCount * kDrawStreamStride);
    EXPECT_EQ(DrawStreamWordOffset(kDrawStreamAll), 0u);
    EXPECT_EQ(DrawStreamWordOffset(kDrawStreamModified), 10u);
    EXPECT_EQ(kDrawStreamAllByteOffset, 0u);
    EXPECT_EQ(kIndirectDrawStrideBytes, 20u); // sizeof(VkDrawIndexedIndirectCommand)
}

// The SoA storage-buffer SET. CBTResources creates one buffer per ordinal and both
// MakeDescriptorSetLayout and WriteDescriptorSet loop 0..kCBTBindingCount using the ordinal AS the
// descriptor binding number, so the enum value is the binding — removing an entry renumbers every
// later one on the compute set, and cbt_layout.glsl's hand-written compute-branch literals must
// move in lockstep (GlslStorageBindingNumbersMatchCpp pins that pairing). The graphics set-2 view
// is NOT renumbered: it declares only gIdxVis (binding 10) and gVertex (binding 12) at fixed
// literals, and MaterialBinder resolves those from DrawBindings by reflected instance name, not by
// CBTBinding ordinal. Pinned per entry so any such change is deliberate and pairs with a GLSL edit.
TEST(CBTLayout, StorageBindingSet)
{
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::HeapID), 0u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::NeighborsA), 1u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::NeighborsB), 2u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::BisectorData), 3u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::Bitfield), 4u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::SumTree), 5u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::WorkQueue), 6u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::IndirectDispatch), 7u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::IndirectDraw), 8u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::IndicesAll), 9u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::IndicesVisible), 10u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::IndicesModified), 11u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::CurrentVertex), 12u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::Validation), 13u);
    EXPECT_EQ(static_cast<uint32_t>(CBTBinding::Count), kCBTBindingCount);
}

// The pool-scaled persistent buffers, in bytes at the default pool. Each index stream is one u32
// per pool slot and the identity index buffer is three (one per triangle corner), so the draw-side
// index buffer alone is 3x any one stream — the figure a sizing decision has to start from.
TEST(CBTLayout, PoolScaledBufferBytesAtDefaultPool)
{
    constexpr uint32_t p = kDefaultBisectorPoolSize;
    constexpr uint64_t kIndexStreamBytes = static_cast<uint64_t>(p) * sizeof(uint32_t);
    EXPECT_EQ(kIndexStreamBytes, 4u * 1024u * 1024u); // 4 MiB per index stream, x3 streams
    EXPECT_EQ(static_cast<uint64_t>(IdentityIndexCount(p)) * sizeof(uint32_t),
              12u * 1024u * 1024u); // 12 MiB identity index buffer
    EXPECT_EQ(IdentityIndexCount(p), 3u * p);
}

// The GLSL compute-branch binding numbers are hand-written literals in cbt_layout.glsl; nothing in
// the C++ build reads them, so a renumber on one side silently misroutes every kernel access on the
// other. Parse the declarations and lock each block to its CBTBinding ordinal (the
// GlslAtlasWindowMatchesCpp pattern). Only the compute branch is parsed — the graphics view
// re-declares two of the same block names against set 2.
TEST(CBTLayout, GlslStorageBindingNumbersMatchCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << "cannot open " << path;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();

    const size_t computeBranch = src.find("!CBT_GRAPHICS_INCLUDE");
    ASSERT_NE(computeBranch, std::string::npos)
        << "cbt_layout.glsl no longer has a !CBT_GRAPHICS_INCLUDE compute branch";
    const std::string computeSrc = src.substr(computeBranch);

    struct BlockBinding
    {
        const char* glslBlock;
        CBTBinding cppBinding;
    };
    constexpr BlockBinding kBlocks[] = {
        {"CBTHeapIDBuffer", CBTBinding::HeapID},
        {"CBTNeighborsABuffer", CBTBinding::NeighborsA},
        {"CBTNeighborsBBuffer", CBTBinding::NeighborsB},
        {"CBTBisectorDataBuffer", CBTBinding::BisectorData},
        {"CBTBitfieldBuffer", CBTBinding::Bitfield},
        {"CBTSumTreeBuffer", CBTBinding::SumTree},
        {"CBTWorkQueueBuffer", CBTBinding::WorkQueue},
        {"CBTIndirectDispatchBuffer", CBTBinding::IndirectDispatch},
        {"CBTIndirectDrawBuffer", CBTBinding::IndirectDraw},
        {"CBTIndicesAllBuffer", CBTBinding::IndicesAll},
        {"CBTIndicesVisibleBuffer", CBTBinding::IndicesVisible},
        {"CBTIndicesModifiedBuffer", CBTBinding::IndicesModified},
        {"CBTVertexBuffer", CBTBinding::CurrentVertex},
        {"CBTValidationBuffer", CBTBinding::Validation},
    };
    static_assert(std::size(kBlocks) == kCBTBindingCount,
                  "every CBTBinding needs a GLSL block in the lock table");

    for (const BlockBinding& b : kBlocks)
    {
        const std::regex re(R"(binding\s*=\s*([0-9]+)\)[^\n]*buffer\s+)" + std::string(b.glslBlock) +
                            R"(\b)");
        std::smatch m;
        ASSERT_TRUE(std::regex_search(computeSrc, m, re))
            << b.glslBlock << " not declared in the cbt_layout.glsl compute branch";
        EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())),
                  static_cast<uint32_t>(b.cppBinding))
            << "cbt_layout.glsl " << b.glslBlock << " binding != C++ CBTBinding ordinal";
    }
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

TEST(CBTLayout, PushConstantsWithinPolicy)
{
    EXPECT_LE(sizeof(CBTPushConstants), 128u); // device push-constant policy
    // 23 words: the block and its GLSL mirror `pc` in cbt_layout.glsl.
    EXPECT_EQ(sizeof(CBTPushConstants), 92u);
}

// The far-field region-reseed link kernel re-derives base root adjacency from a compile-time
// CBT_ROOT_TWIN table baked into cbt_layout.glsl (there is no per-planet upload of the twin links).
// It MUST equal the cross-face twins BuildSphereRoots computes, or a reseeded root would link to the
// wrong neighbor and Validate would flag non-reciprocity. Parse the GLSL literal and lock it to the
// CPU (the GlslAtlasWindowMatchesCpp pattern — no static_assert bridges C++ <-> GLSL).
TEST(CBTLayout, GlslRootTwinTableMatchesCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << "cannot open " << path;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();

    std::smatch m;
    ASSERT_TRUE(std::regex_search(
        src, m, std::regex(R"(CBT_ROOT_TWIN\s*\[\s*24\s*\]\s*=\s*uint\s*\[\s*24\s*\]\s*\(([^)]*)\))")))
        << "cbt_layout.glsl lost the CBT_ROOT_TWIN[24] initializer";
    const std::string body = m[1].str();
    std::array<uint32_t, kSphereRootCount> glsl{};
    uint32_t count = 0;
    const std::regex entryRe(R"((\d+)u)");
    for (std::sregex_iterator it(body.begin(), body.end(), entryRe), end; it != end; ++it)
    {
        ASSERT_LT(count, kSphereRootCount) << "CBT_ROOT_TWIN has more than 24 entries";
        glsl[count++] = static_cast<uint32_t>(std::stoul((*it)[1].str()));
    }
    ASSERT_EQ(count, kSphereRootCount) << "CBT_ROOT_TWIN must have exactly 24 entries";

    const auto roots = BuildSphereRoots();
    for (uint32_t r = 0; r < kSphereRootCount; ++r)
        EXPECT_EQ(glsl[r], roots[r].Neighbors.Twin)
            << "CBT_ROOT_TWIN[" << r << "] diverged from BuildSphereRoots";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// The height-change grid's GLSL constants equal the C++ ones: the cells a side and the uvec4s the cells fill.
TEST(CBTLayout, GlslHeightCellsMirrorCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string src = StripLineComments(SlurpFile(std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl"));
    std::smatch m;
    ASSERT_TRUE(std::regex_search(src, m, std::regex(R"(const\s+uint\s+CBT_HEIGHT_CELL_SIDE\s*=\s*([0-9]+)u?\s*;)")))
        << "CBT_HEIGHT_CELL_SIDE not found in cbt_layout.glsl";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kHeightChangeCellSide);
    ASSERT_TRUE(std::regex_search(src, m, std::regex(R"(const\s+uint\s+CBT_HEIGHT_CELL_VEC4S\s*=\s*([0-9]+)u?\s*;)")))
        << "CBT_HEIGHT_CELL_VEC4S not found in cbt_layout.glsl";
    EXPECT_EQ(static_cast<uint32_t>(std::stoul(m[1].str())), kHeightChangeWords / 4u);
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}

// CPU/GPU agreement for the per-frame ring. The CPU reduces the frame counter with
// CBTFrameRingSlot and pushes that counter UNREDUCED; the shader is the second half of
// the same reduction. Two things must therefore hold, and neither can be static_asserted
// across the C++/GLSL boundary:
//   1. the ring depths are the same number, and
//   2. every GPU ring read reduces pc.frameIndex by that depth — a read that indexed by
//      something else, or by a raw pc.frameIndex, would sample a different element than
//      the CPU wrote this frame.
TEST(CBTLayout, GlslFrameRingMirrorsCpp)
{
#if defined(CBT_SHADER_SOURCE_DIR)
    const std::string path = std::string(CBT_SHADER_SOURCE_DIR) + "/cbt_layout.glsl";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open()) << "cannot open " << path;
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();

    std::smatch m;
    const std::regex depthRe(R"(const\s+uint\s+CBT_FRAME_RING\s*=\s*([0-9]+)u?\s*;)");
    ASSERT_TRUE(std::regex_search(src, m, depthRe)) << "CBT_FRAME_RING not found in cbt_layout.glsl";
    const uint32_t glslRing = static_cast<uint32_t>(std::stoul(m[1].str()));
    EXPECT_EQ(glslRing, kCBTFrameParamsRing)
        << "cbt_layout.glsl CBT_FRAME_RING (" << glslRing << ") != C++ kCBTFrameParamsRing ("
        << kCBTFrameParamsRing << ") — the CPU and GPU halves of CBTFrameRingSlot disagree on "
           "how many elements the ring has";

    // Strip line comments first: the file DOCUMENTS the selector in prose, and prose must
    // not be able to satisfy (or break) the count.
    std::string code = std::regex_replace(src, std::regex(R"(//[^\n]*)"), "");

    const std::regex useRe(R"(pc\.frameIndex)");
    const std::regex reducedRe(R"(pc\.frameIndex\s*%\s*CBT_FRAME_RING)");
    const auto uses = std::distance(std::sregex_iterator(code.begin(), code.end(), useRe),
                                    std::sregex_iterator());
    const auto reduced = std::distance(std::sregex_iterator(code.begin(), code.end(), reducedRe),
                                       std::sregex_iterator());
    EXPECT_GT(uses, 0) << "no GPU ring read found — the mirror lock is inert";
    EXPECT_EQ(uses, reduced)
        << uses - reduced << " of " << uses << " pc.frameIndex uses in cbt_layout.glsl are not "
           "reduced by CBT_FRAME_RING; the push constant carries an UNWRAPPED frame counter, so "
           "an unreduced use indexes past the ring or names a different element than the CPU wrote";
#else
    GTEST_SKIP() << "CBT_SHADER_SOURCE_DIR not defined";
#endif
}
