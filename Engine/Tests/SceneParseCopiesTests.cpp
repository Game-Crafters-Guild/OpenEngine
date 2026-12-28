#include <gtest/gtest.h>

#include "SceneDocDump.h"

#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneValue.h"

#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Scene;

namespace
{
const std::filesystem::path kFile = "counted.scene";

// The requests of one parse of `text` on this thread. A first parse runs before the count, so a
// first use of the parser's statics is not counted.
std::uint64_t ParseRequests(const std::string& text)
{
    SceneDoc first;
    std::string error;
    EXPECT_TRUE(ParseDocument(kFile, text, first, &error)) << error;
    SceneDoc doc;
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    ParseDocument(kFile, text, doc, &error);
    return scope.Count();
}

template <class Read>
std::uint64_t Requests(Read&& read)
{
    read();
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    read();
    return scope.Count();
}

// Longer than the small-string buffer of every standard library the engine builds with.
constexpr std::string_view kLongComponent = "AComponentNameLongerThanAnySmallStringBuffer";
constexpr std::string_view kLongValue = "\"a value longer than any small string buffer holds\"";

struct SceneShape
{
    int entities = 4;
    int lines = 6;
    std::string_view component = "Name";
    std::string_view value = "1";
    bool comments = false;
    std::string_view headerExtra;
    bool componentPerLine = false;
};

std::string MakeScene(const SceneShape& shape)
{
    std::string text = "[scene version=1 name=\"Counted\"]\n";
    for (int e = 0; e < shape.entities; ++e)
    {
        if (shape.comments)
            text += "; a comment line that the parser reads and keeps nothing of, longer than a small string\n\n";
        text += std::format("[entity id=\"e{}\"{}]\n", e, shape.headerExtra);
        for (int line = 0; line < shape.lines; ++line)
        {
            if (shape.comments)
                text += "    \t   \r\n";
            if (shape.componentPerLine)
                text += std::format("{}{}.f = {}\n", shape.component, line, shape.value);
            else
                text += std::format("{}.f{} = {}\n", shape.component, line, shape.value);
        }
    }
    return text;
}
} // namespace

// Lines that the document only reads (comments, blank lines) and header attributes that it does
// not keep make no request.
TEST(SceneParseRequests, LinesAndAttributesNotKeptMakeNoRequest)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const std::uint64_t plain = ParseRequests(MakeScene({}));
    RecordProperty("PlainSceneRequests", std::to_string(plain));
    EXPECT_EQ(ParseRequests(MakeScene({.comments = true})), plain);
    EXPECT_EQ(ParseRequests(MakeScene({.headerExtra = " note=\"an attribute that no reader of a section keeps\""})),
              plain);
}

// A component name is kept once for each entity (its lowered and its authored spelling); the lines
// that name it again only compare it. A value is kept as one string.
TEST(SceneParseRequests, AComponentLineCopiesOnlyWhatTheDocumentKeeps)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const SceneShape shortNames{};
    SceneShape longNames{};
    longNames.component = kLongComponent;
    EXPECT_EQ(ParseRequests(MakeScene(longNames)) - ParseRequests(MakeScene(shortNames)),
              static_cast<std::uint64_t>(2 * shortNames.entities));

    SceneShape longValues{};
    longValues.value = kLongValue;
    EXPECT_EQ(ParseRequests(MakeScene(longValues)) - ParseRequests(MakeScene(shortNames)),
              static_cast<std::uint64_t>(shortNames.entities * shortNames.lines));
}

// Five more fields cost the same on either side of a storage growth boundary, even where
// the debug standard library allocates for each string.
TEST(SceneParseRequests, ShortFieldsDoNotGrowComponentStorageInSteps)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const auto requests = [](int lines) { return ParseRequests(MakeScene({.lines = lines})); };
    const auto six = requests(6);
    EXPECT_EQ(requests(11) - six, six - requests(1));
}

// Give each component one field. Stay below the inline limit so that only the owning
// component list can grow in steps.
TEST(SceneParseRequests, ShortEntitiesDoNotGrowTheirComponentListInSteps)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const auto requests = [](int lines) {
        return ParseRequests(MakeScene({.lines = lines, .componentPerLine = true}));
    };
    const auto four = requests(4);
    EXPECT_EQ(requests(7) - four, four - requests(1));
}

// The sections and the entities are counted before they are stored: two entities more cost the same
// requests at any count. From 63 to 65 entities a vector that doubles moves both the sections (64 to
// 65 of them, with the [scene] header) and the entities (64 to 65) to a larger block.
TEST(SceneParseRequests, AnEntityCostsTheSameAtAnyCount)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const auto requests = [](int entities) { return ParseRequests(MakeScene({.entities = entities})); };
    EXPECT_EQ(requests(65) - requests(63), requests(7) - requests(5));
}

// A tuple or a list is split in place: a float tuple makes no request, and a list value makes one,
// the storage of its items.
TEST(SceneParseRequests, ATupleOrAListIsSplitInPlace)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    float single = 0.0f;
    Float3 f3{};
    Float4 f4{};
    Mathematics::WorldPosition position{};
    EXPECT_EQ(Requests([&] { EXPECT_TRUE(ParseFloat(" 1.25 ", single)); }), 0u);
    EXPECT_EQ(Requests([&] { EXPECT_TRUE(ParseFloat3("(1.5, -2.25, 3e2)", f3)); }), 0u);
    EXPECT_EQ(Requests([&] { EXPECT_TRUE(ParseFloat4("(1, 2, 3, 4)", f4)); }), 0u);
    EXPECT_EQ(Requests([&] { EXPECT_TRUE(ParseWorldPosition("(1000000.125, 2, -3)", position)); }), 0u);

    const auto valueRequests = [](std::string_view text)
    {
        return Requests(
            [text]
            {
                SceneValue value{};
                EXPECT_TRUE(ParseValue(text, value));
            });
    };
    // Each item more costs the same. Where the vector doubles its storage, a list that grew its
    // storage while it splits would not; a vector that grows one item at a time costs the same per
    // item, and only the absolute rows below see it.
    const std::uint64_t twoItems = valueRequests("[1, 2]");
    const std::uint64_t threeItems = valueRequests("[1, 2, 3]");
    EXPECT_EQ(valueRequests("[1, 2, 3, 4]") - threeItems, threeItems - twoItems);

    // A debug standard library makes a request for each container that is made or moved, so the
    // absolute rows hold only where it makes none.
#if !defined(_ITERATOR_DEBUG_LEVEL) || _ITERATOR_DEBUG_LEVEL == 0
    const std::uint64_t item = valueRequests("1");
    EXPECT_EQ(valueRequests("(1, 2, 3, 4)"), 1u + 4u * item);
    EXPECT_EQ(threeItems, 1u + 3u * item);
#endif
}

TEST(SceneParseParity, InterleavedFieldsKeepTheirOrderAcrossStorageGrowth)
{
    std::string text = "[scene version=1]\n[entity id=\"a\"]\nPath.X = first\n";
    for (int i = 0; i < 17; ++i)
        text += std::format("Tag{}\nPath.f{} = {}\n", i, i, i);
    text += "Tag1.X = other\npATH . x = last\nnot a tag\n[entity id=\"b\"]\nPath.X = next\n";

    SceneDoc doc;
    std::string error;
    ASSERT_TRUE(ParseDocument(kFile, text, doc, &error)) << error;
    ASSERT_EQ(doc.entities.size(), 2u);
    const auto& components = doc.entities[0].components;
    ASSERT_EQ(components.size(), 18u);
    EXPECT_EQ(components.front().originalName, "Path");
    const auto& fields = components.front().props;
    ASSERT_EQ(fields.size(), 18u);
    EXPECT_EQ(fields.front().second.originalKey, "x");
    EXPECT_EQ(fields.front().second.value, "last");
    EXPECT_EQ(fields.front().second.line, 39);
    EXPECT_EQ(fields.back().first, "f16");
    EXPECT_TRUE(components[1].props.empty());
    ASSERT_EQ(components[2].props.size(), 1u);
    EXPECT_EQ(components[2].props[0].second.value, "other");
    ASSERT_EQ(doc.entities[0].unreadLines.size(), 1u);
    EXPECT_EQ(doc.entities[0].unreadLines.front().first, 40);
    ASSERT_EQ(doc.entities[1].components.size(), 1u);
    ASSERT_EQ(doc.entities[1].components[0].props.size(), 1u);
    EXPECT_EQ(doc.entities[1].components[0].props[0].second.value, "next");
}

TEST(SceneParseParity, LongSectionsKeepTheFirstFieldPositionAndLastWritePerComponent)
{
    std::string text = "[scene version=1]\n[entity id=\"a\"]\nPath.Point0.X = first\n";
    for (int i = 1; i < 256; ++i)
        text += std::format("Path.Point{}.X = {}\n", i, i);
    text += "Marker\nOther.Label = label\nOther.Point0.X = other\npATH . pOINT0.x = last\n";
    text += "[entity id=\"b\"]\nPath.Point0.X = next\n";
    for (int i = 1; i < 256; ++i)
        text += std::format("Path.Point{}.X = {}\n", i, i);

    SceneDoc doc;
    std::string error;
    ASSERT_TRUE(ParseDocument(kFile, text, doc, &error)) << error;
    ASSERT_EQ(doc.entities.size(), 2u);
    const auto& components = doc.entities[0].components;
    ASSERT_EQ(components.size(), 3u);
    EXPECT_EQ(components[0].originalName, "Path");
    const auto& fields = components[0].props;
    ASSERT_EQ(fields.size(), 256u);
    EXPECT_EQ(fields.front().first, "point0.x");
    EXPECT_EQ(fields.front().second.originalKey, "pOINT0.x");
    EXPECT_EQ(fields.front().second.value, "last");
    EXPECT_EQ(fields.front().second.line, 262);
    EXPECT_EQ(fields.back().first, "point255.x");
    EXPECT_TRUE(components[1].props.empty());
    ASSERT_EQ(components[2].props.size(), 2u);
    EXPECT_EQ(components[2].props.front().second.value, "label");
    EXPECT_EQ(components[2].props.back().second.value, "other");
    ASSERT_EQ(doc.entities[1].components.size(), 1u);
    ASSERT_EQ(doc.entities[1].components[0].props.size(), 256u);
    EXPECT_EQ(doc.entities[1].components[0].props.front().second.value, "next");
}

// Texts the corpus lacked: what each parses to is fixed here.
TEST(SceneParseParity, OddTextsParseToTheirKnownDocument)
{
    const char* const texts[] = {
        // Odd spacing, CRLF, tabs, a padded header, attributes in capitals and a repeated attribute.
        "  [SCENE   Version = 2   name = \"Odd  Name\"  ]  \r\n"
        "\t[entity id=\"a\"   parent=\"\" ID=\"b\" ]\r\n"
        "   Transform.Position   =   (1, 2 ,3)   \r\n"
        "  name.value=\"x\"\r\n"
        "Rigidbody\r\n"
        "not a component line\r\n"
        "Anim.states.idle = 1\r\n",
        // Empty values, a comment inside a section, a property set twice, no name attribute.
        "[scene version=1]\n[entity id=\"e\" parent=\"p\"]\nName.value =\n; comment\nTransform.position = \n"
        "Name.value = \"second\"\n",
        // Nested lists and quoted separators.
        "[scene version=1 name=\"n\"]\n[entity id=\"e\"]\n"
        "Comp.list = [(1, 2), [3, [4, 5]], \"a,b\", \"c = d; [e] (f)\"]\n"
        "Comp.text = \"a = b, c\"\n",
        // Every other section kind.
        "[prefab version=1 name=\"P\"]\n"
        "[include path=\"sub/inc.scene\"]\n"
        "[resource id=\"r 1\" path=\"Assets/a b.png\" guid=\"00000000-0000-0000-0000-000000000001\"]\n"
        "[embed id=\"m\" type=\"material\"]\nBaseColor = (1, 1, 1, 1)\n roughness=0.5 \nnot a property\n"
        "[prefab id=\"i\" source=\"r 1\" parent=\"e\"]\n"
        "child/Transform.position = (0, 1, 0)\n+child/Light\n-child/Audio\n- entity child2\nName.value = \"root\"\n"
        "[subscene id=\"s\" source=\"r 1\"]\nOffset = (1, 2, 3)\nenabled = false\n"
        "[hierarchy_ui]\nexpanded = \"a,b\"\nselection = \"c;d\"\n"
        "[editor_camera]\npos_x = 1.5\nPitch_Deg = \"-20\"\nis_2d = TRUE\n[editor_tilemap]\nanything = 1\n",
        // Refusals with their line.
        "Name.value = 1\n[scene version=1]\n",
        "[scene version=1]\n[entity id=]\n",
        "[blueprint id=\"b\"]\n",
    };
    std::string dumps;
    for (const char* text : texts)
        dumps += Testing::ParseAndDump(kFile, text) + "--\n";
    EXPECT_EQ(dumps,
              "doc prefab false name [Odd  Name] version 2 tick -\nentity [b] parent - line 2\n"
              "  component [transform] [Transform]\n    [position] = [(1, 2 ,3)] line 3 key [Position]\n"
              "  component [name] [name]\n    [value] = [\"x\"] line 4 key [value]\n"
              "  component [rigidbody] [Rigidbody]\n  component [anim] [Anim]\n"
              "    [states.idle] = [1] line 7 key [states.idle]\n  unread 6 [not a component line]\n"
              "hierarchy_ui false\neditor_camera false 0 0 0 0 0 0 false\n--\n"
              "doc prefab false name [counted] version 1 tick -\nentity [e] parent [p] line 2\n"
              "  component [name] [Name]\n    [value] = [\"second\"] line 6 key [value]\n"
              "  component [transform] [Transform]\n    [position] = [] line 5 key [position]\nhierarchy_ui false\n"
              "editor_camera false 0 0 0 0 0 0 false\n--\ndoc prefab false name [n] version 1 tick -\n"
              "entity [e] parent - line 2\n  component [comp] [Comp]\n"
              "    [list] = [[(1, 2), [3, [4, 5\\]\\], \"a,b\", \"c = d; [e\\] (f)\"\\]] line 3 key [list]\n"
              "    [text] = [\"a = b, c\"] line 4 key [text]\nhierarchy_ui false\n"
              "editor_camera false 0 0 0 0 0 0 false\n--\ndoc prefab true name [P] version 1 tick -\n"
              "include [sub/inc.scene] line 2\n"
              "resource [r 1] [r 1] path [Assets/a b.png] guid [00000000-0000-0000-0000-000000000001] line 3\n"
              "embed [m] [m] type [material] guid [] line 4\n    [BaseColor] = [(1, 1, 1, 1)] line 5 key []\n"
              "    [roughness] = [0.5] line 6 key []\nprefab [i] parent [e] source [r 1] line 8\n at [child]\n"
              "  component [transform] [Transform]\n    [position] = [(0, 1, 0)] line 9 key [position]\n at []\n"
              "  component [name] [Name]\n    [value] = [\"root\"] line 13 key [value]\n"
              "  added [child] [light] [Light] line 10\n  removed [child] [audio] [Audio] line 11\n"
              "  removed entity [child2] line 12\n"
              "subscene [s] source [r 1] offset true 1 2 3 enabled false line 14\nhierarchy_ui true\nexpanded [a]\n"
              "expanded [b]\nselected [c]\nselected [d]\neditor_camera true 1.5 0 0 0 -20 0 true\n--\n"
              "refused line 1: Content before header at line 1\n--\n"
              "refused line 2: Invalid section header at line 2\n--\n"
              "refused line 1: Unknown section [blueprint] at line 1. Rename it to [prefab] and the source file to "
              ".prefab, or run convert_project.py on the project.\n--\n");
}

// Each tag of the [hierarchy_ui] lists is trimmed, and an empty tag is dropped.
TEST(SceneParseParity, HierarchyUiTagsAreTrimmed)
{
    SceneDoc doc;
    std::string error;
    ASSERT_TRUE(ParseDocument(kFile,
                              "[scene version=1]\n[hierarchy_ui]\nexpanded = \" a ,\tb , \"\n"
                              "selection = \" c ; d\t;;\"\n",
                              doc, &error))
        << error;
    ASSERT_TRUE(doc.hasHierarchyUi);
    EXPECT_EQ(doc.hierarchyUi.expandedSceneEntityTags, (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(doc.hierarchyUi.selectionSceneEntityTagsOrdered, (std::vector<std::string>{"c", "d"}));
}

// A line with no '=' is a component with no fields when it is an identifier: ASCII letters, digits
// and '_', not led by a digit. Any other line, one with a byte over 127 too, stays unread.
TEST(SceneParseParity, ABareLineIsAComponentOnlyWhenItIsAnIdentifier)
{
    EXPECT_EQ(Testing::ParseAndDump(kFile, "[scene version=1]\n[entity id=\"e\"]\nBare_Tag2\n_lead\n2Lives\n"
                                           "Has-Dash\nCaf\xC3\xA9\n"),
              "doc prefab false name [counted] version 1 tick -\nentity [e] parent - line 2\n"
              "  component [bare_tag2] [Bare_Tag2]\n  component [_lead] [_lead]\n  unread 5 [2Lives]\n"
              "  unread 6 [Has-Dash]\n  unread 7 [Caf\xC3\xA9]\nhierarchy_ui false\n"
              "editor_camera false 0 0 0 0 0 0 false\n");
}

// Texts at the edges of the line rules: whitespace the parser does not trim, a lone carriage return,
// tabs and capitals, a file of one comment, unbalanced values with a NUL byte, five header attributes.
TEST(SceneParseParity, EdgeTextsParseToTheirKnownDocument)
{
    using namespace std::string_literals;
    const std::string texts[] = {
        "[scene version=1 name=\"w\"]\n \t \r\n\f\n\v\n\xC2\xA0\n[entity id=\"e\"]\n \t\r\n\f\n\v\n \xC2\xA0 \nName.value = 1"s,
        "[scene version=1]\r[entity id=\"e\"]\rName.value = 1\r"s,
        "[SCENE\tVERSION=1\tName=\"t\"\tSimulation_Tick=7]\n[Resource ID=\"r\" PATH=\"a.prefab\" Guid=\"g\"]\n"
        "[Entity\tID=\"e\"\tParent=\"p\"]\nName.value\t=\t\"x\"\nNAME.Value = \"y\"\nTransform.Position=\t(1,\t2,\t3)\n"
        "transform.POSITION = (4, 5, 6)\nRigidBody\nrigidbody\n"
        "[Subscene ID=\"s\" Source=\"r\"]\nOFFSET\t=\t(1, 2, 3)\nEnabled = false\n"
        "[prefab Id=\"i\" SOURCE=\"r\"]\nChild/Name.Value = 1\nchild/name.value = 2\n+Child/Light\n-Child/Audio\n"
        "[Embed ID=\"m\" TYPE=\"material\"]\nBaseColor\t=\t1\nbasecolor = 2\n"
        "[Hierarchy_UI]\nEXPANDED\t=\t\"a,b\"\n[Editor_Camera]\nPOS_X\t=\t2\n"s,
        "; only a comment"s,
        "[scene version=1]\n[entity id=\"e\"]\nName.value = \"abc\nComp.list = [1, (2, 3\nComp.close = 1, 2)]\n"
        "Comp.nul = a\0b\nComp.q = \"a, b\nComp.eq = a = b = c\n"s,
        "[scene version=1 a=1 b=2 c=3 d=4 NAME=\"x\" name=\"y\" Version=3]\n"s,
    };
    std::string dumps;
    for (const std::string& text : texts)
        dumps += Testing::ParseAndDump(kFile, text) + "--\n";
    EXPECT_EQ(dumps,
              "doc prefab false name [w] version 1 tick -\nentity [e] parent - line 6\n  component [name] [Name]\n"
              "    [value] = [1] line 11 key [value]\n  unread 8 [\x0C]\n  unread 9 [\x0B]\n"
              "  unread 10 [\xC2\xA0]\nhierarchy_ui false\neditor_camera false 0 0 0 0 0 0 false\n--\n"
              "refused line 1: The section header at line 1 does not end with ']'. Correct the line, then load again\n--\n"
              "doc prefab false name [t] version 1 tick 7\n"
              "resource [r] [r] path [a.prefab] guid [g] line 2\nembed [m] [m] type [material] guid [] line 18\n"
              "    [BaseColor] = [1] line 19 key []\n    [basecolor] = [2] line 20 key []\n"
              "entity [e] parent [p] line 3\n  component [name] [Name]\n    [value] = [\"y\"] line 5 key [Value]\n"
              "  component [transform] [Transform]\n    [position] = [(4, 5, 6)] line 7 key [POSITION]\n"
              "  component [rigidbody] [RigidBody]\nprefab [i] parent - source [r] line 13\n at [Child]\n"
              "  component [name] [Name]\n    [value] = [1] line 14 key [Value]\n at [child]\n"
              "  component [name] [name]\n    [value] = [2] line 15 key [value]\n"
              "  added [Child] [light] [Light] line 16\n  removed [Child] [audio] [Audio] line 17\n"
              "subscene [s] source [r] offset true 1 2 3 enabled false line 10\nhierarchy_ui true\nexpanded [a]\n"
              "expanded [b]\neditor_camera true 2 0 0 0 0 0 false\n--\nrefused line 0: Empty scene file\n--\n"
              "doc prefab false name [counted] version 1 tick -\nentity [e] parent - line 2\n"
              "  component [name] [Name]\n    [value] = [\"abc] line 3 key [value]\n  component [comp] [Comp]\n"
              "    [list] = [[1, (2, 3] line 4 key [list]\n    [close] = [1, 2)\\]] line 5 key [close]\n"
              "    [nul] = [a\x00" "b] line 6 key [nul]\n    [q] = [\"a, b] line 7 key [q]\n"
              "    [eq] = [a = b = c] line 8 key [eq]\nhierarchy_ui false\neditor_camera false 0 0 0 0 0 0 false\n"
              "--\ndoc prefab false name [y] version 3 tick -\nhierarchy_ui false\n"
              "editor_camera false 0 0 0 0 0 0 false\n--\n"s);
}

// A very long line is one property with its whole value.
TEST(SceneParseParity, AVeryLongLineKeepsItsWholeValue)
{
    const std::string value = "\"" + std::string(1 << 20, 'v') + "\"";
    SceneDoc doc;
    std::string error;
    ASSERT_TRUE(ParseDocument(kFile, "[scene version=1]\n[entity id=\"e\"]\nName.value = " + value + "\n", doc, &error))
        << error;
    ASSERT_EQ(doc.entities.size(), 1u);
    ASSERT_EQ(doc.entities[0].components.size(), 1u);
    ASSERT_EQ(doc.entities[0].components[0].props.size(), 1u);
    EXPECT_EQ(doc.entities[0].components[0].props[0].second.value, value);
    EXPECT_EQ(doc.entities[0].components[0].props[0].second.line, 3);
}

// The backup reader reads the [scene] header after comments and blank lines. A repeated backup_of,
// in any letter case, gives the last value.
TEST(SceneParseParity, ABackupNamesTheLastSceneItsHeaderGives)
{
    const std::filesystem::path file = std::filesystem::temp_directory_path() / "SceneParseParity_backup.scene";
    {
        std::ofstream out(file, std::ios::binary);
        out << "; autosave\n\n[scene version=1 BACKUP_OF=\"a.scene\" backup_of=\"b c.scene\"]\n[entity id=\"e\"]\n";
    }
    EXPECT_EQ(ReadSceneBackupOf(file), "b c.scene");
    std::filesystem::remove(file);
}
