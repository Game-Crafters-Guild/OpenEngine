#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/Parsers/UILayoutAssetParser.h"
#include "FileSystem/FileOpenRecorder.h"
#include "ScopedShippedContent.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "UI/Assets/UILayoutAsset.h"
#include "UI/Controls/Label.h"
#include "UI/Internal/AttributeAccess.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/UIElement.h"
#include "UI/UITemplateNode.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::UIParsing;
namespace fs = std::filesystem;

namespace
{

constexpr std::string_view kLayout = R"(<?xml version="1.0"?>
<UI id="hud" class="game">
    <Label id="title" class="big"/>
    <Button id="ok"/>
</UI>)";
constexpr std::string_view kNotALayout = "<Table><Row id=\"a\"/></Table>";

// Tag, id and children of a parsed layout's tree, in document order.
std::string TreeOf(const UITemplateNode& node)
{
    std::string text = node.TagName + "#" + node.Id + "(";
    for (const std::unique_ptr<UITemplateNode>& child : node.Children)
        text += TreeOf(*child);
    return text + ")";
}

std::string TreeOf(const UIElement& element)
{
    std::string text = std::string(UIAttributeAccess::GetDebugTypeName(element)) + "#" + element.GetId() + "(";
    for (const std::unique_ptr<UIElement>& child : element.GetChildren())
        text += TreeOf(*child);
    return text + ")";
}

// What each reader of a layout gives; empty where it failed.
struct LayoutReads
{
    std::string AssetTree;    // UILayoutAsset::Load: the asset road, the control
    std::string TemplateTree; // ParseLayoutTemplateFromFile
    std::string ElementTree;  // ParseLayoutFromFile
    bool TemplateNamesItsFile = false;
    bool XmlIsALayout = false;
    bool OtherXmlIsALayout = true;
};

// A game's layouts are read first loose, then only from a packed file mounted alone at the game's folder, as a
// shipped run mounts it: the same trees, and the same answer to "is this .xml a layout".
class LayoutsFromPackedContentTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        Write("UI/hud.uxml", kLayout);
        Write("UI/panel.xml", kLayout);
        Write("Data/table.xml", kNotALayout);
    }

    void TearDown() override { m_Packed.reset(); }

    LayoutReads Read() const
    {
        LayoutReads reads;
        const fs::path hud = m_Game / "UI/hud.uxml";
        UILayoutAsset asset(GUID::Generate(), hud);
        if (asset.Load() && asset.GetRoot())
            reads.AssetTree = TreeOf(*asset.GetRoot());
        std::unique_ptr<UITemplateNode> templateRoot;
        if (XMLParser::ParseLayoutTemplateFromFile(hud, templateRoot) && templateRoot)
        {
            reads.TemplateTree = TreeOf(*templateRoot);
            reads.TemplateNamesItsFile = templateRoot->SourceFileName() == PathToUtf8(hud);
        }
        std::unique_ptr<UIElement> elementRoot;
        if (XMLParser::ParseLayoutFromFile(hud, elementRoot) && elementRoot)
            reads.ElementTree = TreeOf(*elementRoot);
        const UILayoutAssetParser parser;
        reads.XmlIsALayout = parser.CanParse(m_Game / "UI/panel.xml");
        reads.OtherXmlIsALayout = parser.CanParse(m_Game / "Data/table.xml");
        return reads;
    }

    // The sniff of panel.xml as a layout's own decode runs it: inside a published input set that holds no file.
    bool PanelIsALayoutInsideADecode() const
    {
        AssetDecodeInputFiles published;
        const ScopedAssetDecodeInputFiles decode(&published);
        return UILayoutAssetParser().CanParse(m_Game / "UI/panel.xml");
    }

    // Every layout and XML file moves into the packed file; no such file is left on disk.
    void MoveLayoutsIntoThePackedFile()
    {
        for (const auto& [entry, bytes] : m_Written)
            ASSERT_TRUE(fs::remove(m_Game / entry)) << entry;
        m_Packed.emplace(m_Root.Path() / "Content.gepak", m_Game, m_Written);
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(m_Root.Path()))
        {
            ASSERT_NE(entry.path().extension(), ".uxml") << "a layout is still on disk: " << PathToUtf8(entry.path());
            ASSERT_NE(entry.path().extension(), ".xml") << "an XML file is still on disk: " << PathToUtf8(entry.path());
        }
    }

  private:
    void Write(const std::string& entry, std::string_view text)
    {
        const fs::path path = m_Game / entry;
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        m_Written.emplace_back(entry, std::vector<std::uint8_t>(text.begin(), text.end()));
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_layouts_packed")};
    const fs::path m_Game = m_Root.Path() / "Game";
    FileSystem::ScopedShippedContent::Files m_Written;
    std::optional<FileSystem::ScopedShippedContent> m_Packed;
};

TEST_F(LayoutsFromPackedContentTests, ALayoutOnlyInThePackedFileParsesAsItDidLoose)
{
    const LayoutReads loose = Read();
    EXPECT_EQ(loose.AssetTree, "ui#hud(label#title()button#ok())");
    EXPECT_EQ(loose.TemplateTree, loose.AssetTree);
    EXPECT_TRUE(loose.TemplateNamesItsFile) << "the template's nodes do not name hud.uxml, which load warnings show";
    // A button builds its own label.
    EXPECT_EQ(loose.ElementTree, "UI#hud(label#title()button#ok(label#()))");
    EXPECT_TRUE(loose.XmlIsALayout);
    EXPECT_FALSE(loose.OtherXmlIsALayout);

    MoveLayoutsIntoThePackedFile();
    const LayoutReads packed = Read();
    EXPECT_EQ(packed.AssetTree, loose.AssetTree);
    EXPECT_EQ(packed.TemplateTree, loose.TemplateTree);
    EXPECT_EQ(packed.TemplateNamesItsFile, loose.TemplateNamesItsFile);
    EXPECT_EQ(packed.ElementTree, loose.ElementTree);
    EXPECT_EQ(packed.XmlIsALayout, loose.XmlIsALayout);
    EXPECT_EQ(packed.OtherXmlIsALayout, loose.OtherXmlIsALayout);
}

// A layout's own load runs the sniff inside its decode, whose published inputs hold no file: the sniff reads the .xml
// itself, loose and from the packed file, so the layout is not made as plain XML.
TEST_F(LayoutsFromPackedContentTests, AnXmlLayoutSniffedInsideADecodeIsALayout)
{
    EXPECT_TRUE(PanelIsALayoutInsideADecode()) << "loose";
    MoveLayoutsIntoThePackedFile();
    EXPECT_TRUE(PanelIsALayoutInsideADecode()) << "packed";
}

// What the two by-path parsers give a layout's first child: the template's text, note and line, then the element's
// text and note.
std::string FirstChildReadOf(const fs::path& layout)
{
    std::string read;
    std::unique_ptr<UITemplateNode> templateRoot;
    if (XMLParser::ParseLayoutTemplateFromFile(layout, templateRoot) && templateRoot && !templateRoot->Children.empty())
    {
        const UITemplateNode& child = *templateRoot->Children.front();
        read += "template text [" + child.Attributes.at("text") + "] note [" + child.Attributes.at("note") + "] line " +
                std::to_string(child.SourceLine) + "; ";
    }
    std::unique_ptr<UIElement> elementRoot;
    if (XMLParser::ParseLayoutFromFile(layout, elementRoot) && elementRoot && !elementRoot->GetChildren().empty())
    {
        const UIElement& child = *elementRoot->GetChildren().front();
        const auto* label = dynamic_cast<const Label*>(&child);
        const std::string* note = UIAttributeAccess::FindAuthoredAttribute(child, "note");
        read += "element text [" + (label ? label->GetText() : std::string("no label")) + "] note [" +
                (note ? *note : std::string("none")) + "]";
    }
    return read;
}

// The by-path parsers read bytes: a layout file with CRLF line ends gives the text, attribute value and line its LF
// form gives, where a line end falls inside the text and inside the value.
TEST(LayoutLineEndTests, ALayoutWithCrlfLineEndsParsesAsItsLfForm)
{
    constexpr std::string_view kLfLayout = "<UI id=\"hud\">\n<Label id=\"title\" note=\"one\ntwo\">one\ntwo</Label>\n</UI>";
    std::string crlf;
    for (const char c : kLfLayout)
        crlf += c == '\n' ? std::string("\r\n") : std::string(1, c);
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_layout_line_ends")};
    std::ofstream(folder.Path() / "lf.uxml", std::ios::binary) << kLfLayout;
    std::ofstream(folder.Path() / "crlf.uxml", std::ios::binary) << crlf;

    const std::string lf = FirstChildReadOf(folder.Path() / "lf.uxml");
    EXPECT_NE(lf.find("template text [one\ntwo]"), std::string::npos) << lf;
    EXPECT_NE(lf.find("element text [one\ntwo]"), std::string::npos) << lf;
    EXPECT_EQ(FirstChildReadOf(folder.Path() / "crlf.uxml"), lf);
}

// The sniff of an .xml file reads its first bytes only: a large data file is not read whole to be told from a layout.
TEST(LayoutSniffTests, AnXmlFileIsToldFromALayoutByItsFirstBytesOnly)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_layout_sniff")};
    const fs::path table = root.Path() / "table.xml";
    constexpr std::uint64_t kFileBytes = 64 * 1024;
    {
        std::ofstream file(table, std::ios::binary);
        file << "<Table>" << std::string(kFileBytes - 15, ' ') << "</Table>";
    }
    ASSERT_EQ(fs::file_size(table), kFileBytes);

    FileOpenRecorder::Start();
    EXPECT_FALSE(UILayoutAssetParser().CanParse(table));
    const std::vector<RecordedFileOpen> files = FileOpenRecorder::Stop();
    const auto read = std::ranges::find_if(
        files, [](const RecordedFileOpen& file) { return file.Path.ends_with("/table.xml"); });
    ASSERT_NE(read, files.end()) << "the sniff opened no file";
    EXPECT_EQ(read->Opens, 1u);
    EXPECT_EQ(read->BytesRead, 8192u) << "the sniff read more than its prefix of a " << kFileBytes << "-byte file";
}

// The sniff takes an .xml extension in any case: a data file named in capitals is still told from a layout.
TEST(LayoutSniffTests, AnXmlFileNamedInCapitalsIsToldFromALayout)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_layout_sniff_case")};
    std::ofstream(root.Path() / "PANEL.XML", std::ios::binary) << kLayout;
    std::ofstream(root.Path() / "TABLE.XML", std::ios::binary) << kNotALayout;
    EXPECT_TRUE(UILayoutAssetParser().CanParse(root.Path() / "PANEL.XML"));
    EXPECT_FALSE(UILayoutAssetParser().CanParse(root.Path() / "TABLE.XML")) << "a data file in capitals is a layout";
}

// The sniff's scan is bounded in steps, and white space before the root tag takes one step however long it is.
TEST(LayoutSniffTests, ALayoutWithLongWhiteSpaceBeforeItsRootIsALayout)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_layout_sniff_space")};
    const fs::path layout = root.Path() / "spaced.xml";
    std::ofstream(layout, std::ios::binary) << "<?xml version=\"1.0\"?>" << std::string(80, '\n') << "<UI id=\"hud\"/>";
    EXPECT_TRUE(UILayoutAssetParser().CanParse(layout)) << "80 line ends before the root hide the layout";
}

} // namespace
