// The Editor's static text holds only characters that every face the Editor ships draws: the text of
// its layouts (.uxml) and the text it writes into a new surface shader, which opens in its script
// editor. Text built in C++ at run time (labels, menus, tooltips) is outside these walks.

#include "EditorFaceCoverage.h"

#include "Rendering/Materials/SurfaceShaderTemplate.h"
#include "UI/Controls/Label.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/Utf8Helpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace
{
namespace EditorTextGlyphCoverage
{
namespace fs = std::filesystem;
using EditorTesting::EditorFaceCoverage;

// Every layout of the Editor, of the UI module's controls and of the packages' Editor UI.
std::vector<fs::path> EditorLayoutRoots()
{
    std::vector<fs::path> roots = {fs::path(GE_EDITOR_SOURCE_DIR) / "Assets", fs::path(GE_UI_MODULE_SOURCE_DIR) / "Assets"};
    for (const auto& package : fs::directory_iterator(fs::path(GE_REPO_SOURCE_DIR) / "Packages"))
    {
        if (fs::is_directory(package.path() / "Assets"))
            roots.push_back(package.path() / "Assets");
    }
    return roots;
}

// The layout text with each comment replaced by spaces, so that line numbers stay.
std::string WithoutXmlComments(std::string text)
{
    size_t start = text.find("<!--");
    while (start != std::string::npos)
    {
        const size_t end = text.find("-->", start + 4);
        const size_t stop = end == std::string::npos ? text.size() : end + 3;
        for (size_t i = start; i < stop; ++i)
        {
            if (text[i] != '\n')
                text[i] = ' ';
        }
        start = text.find("<!--", stop);
    }
    return text;
}

enum class XmlNumericRefStatus
{
    None,
    Valid,
    InvalidValue,
};

// Parses one decimal (&#1488;) or lowercase-x hex (&#x5D0;) XML 1.0 numeric character reference at `start`.
// Returns None for incomplete syntax (left literal by pugixml), or InvalidValue for 0, surrogates, or > 0x10FFFF.
XmlNumericRefStatus ParseXmlNumericCharacterReference(std::string_view text,
                                                      size_t start,
                                                      uint32_t& outCodePoint,
                                                      size_t& outEnd)
{
    constexpr uint32_t kMaxUnicodeCodePoint = 0x10FFFFu;
    constexpr uint32_t kSurrogateFirst = 0xD800u;
    constexpr uint32_t kSurrogateLast = 0xDFFFu;

    if (text.size() - start < 4u || text[start] != '&' || text[start + 1] != '#')
        return XmlNumericRefStatus::None;

    size_t cursor = start + 2;
    uint32_t base = 10u;
    if (text[cursor] == 'x')
    {
        base = 16u;
        ++cursor;
    }

    const size_t digitsStart = cursor;
    uint32_t codePoint = 0u;
    bool exceedsUnicodeMax = false;
    while (cursor < text.size() && text[cursor] != ';')
    {
        const char ch = text[cursor];
        uint32_t digit = 0u;
        if (ch >= '0' && ch <= '9')
            digit = static_cast<uint32_t>(ch - '0');
        else if (base == 16u && ch >= 'a' && ch <= 'f')
            digit = static_cast<uint32_t>(10 + (ch - 'a'));
        else if (base == 16u && ch >= 'A' && ch <= 'F')
            digit = static_cast<uint32_t>(10 + (ch - 'A'));
        else
            return XmlNumericRefStatus::None;

        if (!exceedsUnicodeMax)
        {
            if (codePoint > (kMaxUnicodeCodePoint - digit) / base)
                exceedsUnicodeMax = true;
            else
                codePoint = codePoint * base + digit;
        }
        ++cursor;
    }

    if (cursor == digitsStart || cursor >= text.size() || text[cursor] != ';')
        return XmlNumericRefStatus::None;

    outEnd = cursor + 1;
    if (exceedsUnicodeMax || codePoint == 0u || (codePoint >= kSurrogateFirst && codePoint <= kSurrogateLast))
        return XmlNumericRefStatus::InvalidValue;

    outCodePoint = codePoint;
    return XmlNumericRefStatus::Valid;
}

// Replaces each valid XML numeric character reference in one layout line with its UTF-8 bytes,
// and appends each syntactically complete invalid reference (raw text) to `invalidReferences`.
std::string DecodeXmlNumericCharacterReferences(std::string_view line, std::vector<std::string>& invalidReferences)
{
    std::string decoded;
    decoded.reserve(line.size());
    size_t cursor = 0;
    while (cursor < line.size())
    {
        if (line[cursor] == '&')
        {
            uint32_t codePoint = 0u;
            size_t refEnd = 0;
            const XmlNumericRefStatus status = ParseXmlNumericCharacterReference(line, cursor, codePoint, refEnd);
            if (status == XmlNumericRefStatus::Valid)
            {
                decoded += GameEngine::Utf8::Encode(codePoint);
                cursor = refEnd;
                continue;
            }
            if (status == XmlNumericRefStatus::InvalidValue)
            {
                invalidReferences.emplace_back(line.substr(cursor, refEnd - cursor));
                cursor = refEnd;
                continue;
            }
        }
        decoded.push_back(line[cursor]);
        ++cursor;
    }
    return decoded;
}

// One entry per lacked character or invalid numeric character reference in `layoutText`, prefixed with
// `label` and its raw line number. CDATA sections are scanned conservatively (no repo .uxml uses CDATA).
std::vector<std::string> CollectLackedLayoutCharacters(const EditorFaceCoverage& faces,
                                                       std::string_view layoutText,
                                                       std::string_view label)
{
    std::vector<std::string> results;
    const std::string text = WithoutXmlComments(std::string(layoutText));
    size_t lineStart = 0;
    for (size_t lineNumber = 1; lineStart <= text.size(); ++lineNumber)
    {
        const size_t lineEnd = std::min(text.find('\n', lineStart), text.size());
        const std::string_view line(text.data() + lineStart, lineEnd - lineStart);
        std::vector<std::string> invalidReferences;
        const std::string decodedLine = DecodeXmlNumericCharacterReferences(line, invalidReferences);
        const std::string prefix = std::string(label) + ":" + std::to_string(lineNumber) + ": ";
        for (const std::string& invalidRef : invalidReferences)
            results.push_back(prefix + "invalid XML numeric character reference " + invalidRef);
        for (const std::string& lacked : faces.DescribeLackedCharacters(decodedLine))
            results.push_back(prefix + lacked);
        lineStart = lineEnd + 1;
    }
    return results;
}

} // namespace EditorTextGlyphCoverage
} // namespace

TEST(EditorTextGlyphCoverageTests, EveryLayoutHoldsOnlyCharactersThatTheEditorFacesDraw)
{
    EditorTesting::EditorFaceCoverage faces;
    ASSERT_TRUE(faces.LoadEditorFaces(std::filesystem::path(GE_EDITOR_SOURCE_DIR)));

    size_t layoutCount = 0;
    std::string failures;
    for (const std::filesystem::path& root : EditorTextGlyphCoverage::EditorLayoutRoots())
    {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
        {
            if (entry.path().extension() != ".uxml")
                continue;
            ++layoutCount;
            std::ifstream file(entry.path(), std::ios::binary);
            const std::string rawText((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            for (const std::string& lacked :
                 EditorTextGlyphCoverage::CollectLackedLayoutCharacters(faces, rawText, entry.path().generic_string()))
                failures += "\n  " + lacked;
        }
    }
    EXPECT_GT(layoutCount, 50u) << "the walk found almost no layouts: check the source roots";
    EXPECT_TRUE(failures.empty()) << "replace each character with words that the faces draw:" << failures;
}

TEST(EditorTextGlyphCoverageTests, LayoutGuardCatchesNumericCharacterReferences)
{
    GameEngine::UIRegistration::RegisterBuiltInControls();

    const std::string xml =
        R"(<UIElement><Label id="attr" text="&#1488;&#x05D0;" /><Label id="inner">&#1488;&#x05D0;</Label><Label id="upper" text="&#X05D0;" /><Label id="wrap" text="&#x1000005D0;" /></UIElement>)";
    std::unique_ptr<GameEngine::UIElement> root;
    ASSERT_TRUE(GameEngine::UIParsing::XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_NE(root, nullptr);
    ASSERT_EQ(root->GetChildren().size(), 4u);
    auto* attrLabel = dynamic_cast<GameEngine::Label*>(root->GetChildren()[0].get());
    auto* innerLabel = dynamic_cast<GameEngine::Label*>(root->GetChildren()[1].get());
    auto* upperLabel = dynamic_cast<GameEngine::Label*>(root->GetChildren()[2].get());
    auto* wrapLabel = dynamic_cast<GameEngine::Label*>(root->GetChildren()[3].get());
    ASSERT_NE(attrLabel, nullptr);
    ASSERT_NE(innerLabel, nullptr);
    ASSERT_NE(upperLabel, nullptr);
    ASSERT_NE(wrapLabel, nullptr);
    EXPECT_EQ(attrLabel->GetText(), "\xD7\x90\xD7\x90");
    EXPECT_EQ(innerLabel->GetText(), "\xD7\x90\xD7\x90");
    EXPECT_EQ(upperLabel->GetText(), "&#X05D0;");
    EXPECT_EQ(wrapLabel->GetText(), "\xD7\x90");

    EditorTesting::EditorFaceCoverage faces;
    ASSERT_TRUE(faces.LoadEditorFaces(std::filesystem::path(GE_EDITOR_SOURCE_DIR)));

    {
        const std::vector<std::string> lacked =
            EditorTextGlyphCoverage::CollectLackedLayoutCharacters(faces, R"(<Label text="&#1488;&#x05D0;" />)", "refs.uxml");
        ASSERT_EQ(lacked.size(), 2u);
        EXPECT_TRUE(lacked[0].starts_with("refs.uxml:1: U+05D0 lacked by ")) << lacked[0];
        EXPECT_TRUE(lacked[1].starts_with("refs.uxml:1: U+05D0 lacked by ")) << lacked[1];
    }

    {
        // Numeric newlines, carriage returns, and CRLF line endings must not shift reported raw line numbers.
        const std::string multiline = "<Label text=\"&#10;&#13;&#xA;&#x05D0;&#x5d0;\" />\r\n<Label>&#x1F600;&#x10FFFF;</Label>\r\n";
        const std::vector<std::string> lacked =
            EditorTextGlyphCoverage::CollectLackedLayoutCharacters(faces, multiline, "lines.uxml");
        ASSERT_EQ(lacked.size(), 4u);
        EXPECT_TRUE(lacked[0].starts_with("lines.uxml:1: U+05D0 lacked by ")) << lacked[0];
        EXPECT_TRUE(lacked[1].starts_with("lines.uxml:1: U+05D0 lacked by ")) << lacked[1];
        EXPECT_TRUE(lacked[2].starts_with("lines.uxml:2: U+1F600 lacked by ")) << lacked[2];
        EXPECT_TRUE(lacked[3].starts_with("lines.uxml:2: U+10FFFF lacked by ")) << lacked[3];
    }

    {
        const std::vector<std::string> lacked = EditorTextGlyphCoverage::CollectLackedLayoutCharacters(
            faces, R"(<Label text="&#000000000000000000001488;" />)", "zeros.uxml");
        ASSERT_EQ(lacked.size(), 1u);
        EXPECT_TRUE(lacked[0].starts_with("zeros.uxml:1: U+05D0 lacked by ")) << lacked[0];
    }

    {
        const std::vector<std::string> lacked = EditorTextGlyphCoverage::CollectLackedLayoutCharacters(
            faces, R"(<Label text="&#999999999999999&#1488;" />)", "after-overflow.uxml");
        ASSERT_EQ(lacked.size(), 1u);
        EXPECT_TRUE(lacked[0].starts_with("after-overflow.uxml:1: U+05D0 lacked by ")) << lacked[0];
    }

    {
        const std::string allowed = "<!-- &#1488;\n&#x05D0; -->\n<Label text=\"&#65;&amp;#1488;\" />\n";
        EXPECT_TRUE(EditorTextGlyphCoverage::CollectLackedLayoutCharacters(faces, allowed, "comments.uxml").empty());

        const std::string afterComment = "<!-- &#1488;\n&#x05D0; -->\n<Label text=\"&#1488;\" />\n";
        const std::vector<std::string> lacked =
            EditorTextGlyphCoverage::CollectLackedLayoutCharacters(faces, afterComment, "after-comment.uxml");
        ASSERT_EQ(lacked.size(), 1u);
        EXPECT_TRUE(lacked[0].starts_with("after-comment.uxml:3: U+05D0 lacked by ")) << lacked[0];
    }

    {
        // Incomplete syntax and uppercase-X hex are left literal ASCII by XMLParser, so they add no missing glyph.
        const std::string undecoded = R"(<Label text="&#;&#x;&#X;&#X05D0;&#xZZ;&#12a;&#1488" />)";
        EXPECT_TRUE(EditorTextGlyphCoverage::CollectLackedLayoutCharacters(faces, undecoded, "undecoded.uxml").empty());
    }

    {
        // Syntactically complete zero, surrogate, out-of-range, and overflowing references are decoded by pugixml
        // (truncating, emitting invalid UTF-8, or wrapping 32-bit values) and must be flagged with their line number.
        const std::string invalid =
            "<Label text=\"&#0;&#x0;&#55296;&#xD800;&#xDFFF;\" />\n"
            "<Label text=\"&#1114112;&#x110000;&#x1000005D0;&#999999999999999999999;&#xFFFFFFFFFFFFFFFFFFFF;\" />\n";
        const std::vector<std::string> lacked =
            EditorTextGlyphCoverage::CollectLackedLayoutCharacters(faces, invalid, "invalid.uxml");
        ASSERT_EQ(lacked.size(), 10u);
        EXPECT_EQ(lacked[0], "invalid.uxml:1: invalid XML numeric character reference &#0;");
        EXPECT_EQ(lacked[1], "invalid.uxml:1: invalid XML numeric character reference &#x0;");
        EXPECT_EQ(lacked[2], "invalid.uxml:1: invalid XML numeric character reference &#55296;");
        EXPECT_EQ(lacked[3], "invalid.uxml:1: invalid XML numeric character reference &#xD800;");
        EXPECT_EQ(lacked[4], "invalid.uxml:1: invalid XML numeric character reference &#xDFFF;");
        EXPECT_EQ(lacked[5], "invalid.uxml:2: invalid XML numeric character reference &#1114112;");
        EXPECT_EQ(lacked[6], "invalid.uxml:2: invalid XML numeric character reference &#x110000;");
        EXPECT_EQ(lacked[7], "invalid.uxml:2: invalid XML numeric character reference &#x1000005D0;");
        EXPECT_EQ(lacked[8], "invalid.uxml:2: invalid XML numeric character reference &#999999999999999999999;");
        EXPECT_EQ(lacked[9], "invalid.uxml:2: invalid XML numeric character reference &#xFFFFFFFFFFFFFFFFFFFF;");
    }
}

TEST(EditorTextGlyphCoverageTests, NewSurfaceShaderHoldsOnlyCharactersThatTheEditorFacesDraw)
{
    EditorTesting::EditorFaceCoverage faces;
    ASSERT_TRUE(faces.LoadEditorFaces(std::filesystem::path(GE_EDITOR_SOURCE_DIR)));

    std::string failures;
    for (const std::string& lacked : faces.DescribeLackedCharacters(GameEngine::Rendering::MakeSurfaceShaderTemplateSource()))
        failures += "\n  " + lacked;
    EXPECT_TRUE(failures.empty()) << "the script editor draws a box for each of these:" << failures;
}
