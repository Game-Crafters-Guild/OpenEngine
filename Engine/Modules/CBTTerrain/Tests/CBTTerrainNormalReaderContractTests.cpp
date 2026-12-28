// Every shader read of the level-0 terrain normal maps (the unified map, the atlas slots, the atlas coarse field) reaches
// the shared decode CBT_DecodeTerrainNormal (cbt_atlas.glsl): the maps store the slope, and a reader that rebuilds y from
// the texel as a unit normal's x and z draws a 45-degree slope as a wall. The test reads the shader sources of every
// module (GE_ENGINE_MODULES_DIR), so a reader in a new file or a new module is found.

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

namespace
{

// The names the three maps go by in the shaders: their bindless indices, the compat profile's textures bound to them
// (CBTRenderFeature.cpp cbt_Normalmap, cbt_AtlasNormal, cbt_AtlasNormalCoarse; TerrainGrassRenderFeature.cpp
// gGrassNormalmap at compute binding 14 and gGrassVtxNormalmap at material binding 27) and the surface's tap macros.
const char* const kMapNames[] = {"NormalmapBindless",  "AtlasNormalBindless", "AtlasNormalCoarseBindless",
                                 "gGrassNormalmap",    "gGrassVtxNormalmap",  "cbt_Normalmap",
                                 "cbt_AtlasNormal",    "normalmapIdx",        "CBT_SAMPLE_NORMALMAP",
                                 "CBT_SAMPLE_ATLAS_NORMAL"};
// What makes a statement a read of a texture.
const char* const kReadCalls[] = {"texture(", "textureLod(", "texelFetch(", "textureGather(", "textureGrad(",
                                  "Tap(",     "_TAP(",       "CBT_SAMPLE_"};
constexpr const char* kDecode = "CBT_DecodeTerrainNormal(";

struct Statement
{
    std::string Text;
    int Line = 0;
};

bool Contains(const std::string& text, const char* token)
{
    return text.find(token) != std::string::npos;
}

bool ContainsWord(const std::string& text, const std::string& word)
{
    for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + 1))
    {
        const bool startOk = at == 0 || !(std::isalnum(static_cast<unsigned char>(text[at - 1])) || text[at - 1] == '_');
        const size_t end = at + word.size();
        const bool endOk = end >= text.size() || !(std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_');
        if (startOk && endOk)
            return true;
    }
    return false;
}

// The source's statements, comments and preprocessor lines left out, each ended by ';', '{' or '}'. A statement that
// closes a function (a '}' at the start of a line) is kept as "}" so a reader's search stops there.
std::vector<Statement> Statements(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    std::vector<Statement> out;
    Statement current;
    std::string line;
    int number = 0;
    while (std::getline(stream, line))
    {
        ++number;
        if (const size_t comment = line.find("//"); comment != std::string::npos)
            line.erase(comment);
        const size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#')
            continue;
        if (first == 0 && line[0] == '}')
        {
            out.push_back({"}", number});
            current = {};
            continue;
        }
        if (current.Text.empty())
            current.Line = number;
        current.Text += line + " ";
        if (line.find_first_of(";{}") != std::string::npos)
        {
            out.push_back(current);
            current = {};
        }
    }
    return out;
}

bool IsMapRead(const std::string& text)
{
    const bool namesMap = std::any_of(std::begin(kMapNames), std::end(kMapNames),
                                      [&](const char* name) { return Contains(text, name); });
    const bool reads = std::any_of(std::begin(kReadCalls), std::end(kReadCalls),
                                   [&](const char* call) { return Contains(text, call); });
    return namesMap && reads;
}

// The variable a statement assigns, or empty: the identifier before the statement's first '=' that is not '=='.
std::string AssignedName(const std::string& text)
{
    for (size_t at = text.find('='); at != std::string::npos; at = text.find('=', at + 1))
    {
        const bool comparison = (at + 1 < text.size() && text[at + 1] == '=') ||
                                (at > 0 && std::string("=!<>").find(text[at - 1]) != std::string::npos);
        if (comparison)
            continue;
        size_t end = at;
        while (end > 0 && std::isspace(static_cast<unsigned char>(text[end - 1])))
            --end;
        size_t begin = end;
        while (begin > 0 && (std::isalnum(static_cast<unsigned char>(text[begin - 1])) || text[begin - 1] == '_'))
            --begin;
        return text.substr(begin, end - begin);
    }
    return {};
}

// True when the read at `index` reaches the decode inside its function: in its own statement, or through the
// variables that its value flows into.
bool ReachesTheDecode(const std::vector<Statement>& statements, size_t index)
{
    if (Contains(statements[index].Text, kDecode))
        return true;
    std::set<std::string> carriers;
    if (const std::string name = AssignedName(statements[index].Text); !name.empty())
        carriers.insert(name);
    for (size_t i = index + 1; i < statements.size() && statements[i].Text != "}" && !carriers.empty(); ++i)
    {
        const std::string& text = statements[i].Text;
        const bool carries = std::any_of(carriers.begin(), carriers.end(),
                                         [&](const std::string& name) { return ContainsWord(text, name); });
        if (!carries)
            continue;
        if (Contains(text, kDecode))
            return true;
        if (const std::string name = AssignedName(text); !name.empty())
            carriers.insert(name);
    }
    return false;
}

std::vector<std::string> ReadersOffTheDecode(const char* directory)
{
    std::vector<std::string> offenders;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(directory))
    {
        const std::string extension = entry.path().extension().string();
        if (extension != ".glsl" && extension != ".comp" && extension != ".vert" && extension != ".frag")
            continue;
        const std::vector<Statement> statements = Statements(entry.path());
        for (size_t i = 0; i < statements.size(); ++i)
            if (IsMapRead(statements[i].Text) && !ReachesTheDecode(statements, i))
                offenders.push_back(entry.path().filename().string() + ":" + std::to_string(statements[i].Line));
    }
    return offenders;
}

// The readers found, so a scan that finds nothing cannot pass by accident.
size_t CountMapReads(const char* directory)
{
    size_t reads = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(directory))
    {
        const std::string extension = entry.path().extension().string();
        if (extension != ".glsl" && extension != ".comp")
            continue;
        for (const Statement& statement : Statements(entry.path()))
            reads += IsMapRead(statement.Text) ? 1u : 0u;
    }
    return reads;
}

} // namespace

TEST(CBTTerrainNormalReaderContract, EveryReadOfTheLevel0NormalMapsReachesTheSharedDecode)
{
#if defined(GE_ENGINE_MODULES_DIR) && defined(CBT_SHADER_SOURCE_DIR) && defined(TERRAIN_GRASS_SHADER_SOURCE_DIR)
    for (const std::string& offender : ReadersOffTheDecode(GE_ENGINE_MODULES_DIR))
        ADD_FAILURE() << offender << " reads a level-0 terrain normal map without CBT_DecodeTerrainNormal";
    // The terrain surface's unified, compat and atlas taps; grass placement, the blade vertex, the root and the compat
    // ground color.
    EXPECT_GE(CountMapReads(CBT_SHADER_SOURCE_DIR), 4u);
    EXPECT_GE(CountMapReads(TERRAIN_GRASS_SHADER_SOURCE_DIR), 4u);
#else
    FAIL() << "GE_ENGINE_MODULES_DIR, CBT_SHADER_SOURCE_DIR or TERRAIN_GRASS_SHADER_SOURCE_DIR is not defined: build "
              "this file in CBTLayoutTests";
#endif
}
