#include "Panels/Script/ScriptTextArea.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Rendering/Text/FontAtlas.h"
#include "RobotoTestFont.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIManager.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Editor
{
namespace
{

constexpr float kElementX = 24.0f;
constexpr float kElementY = 32.0f;
constexpr float kElementWidth = 640.0f;
constexpr float kElementHeight = 320.0f;
constexpr float kFontSizePx = 16.0f;
// Matches kUiAtlasPixelSize so glyph advances stay exact 1/64 px binary fractions for tie tests.
constexpr float kExactAtlasFontSizePx = 20.0f;
constexpr float kPaddingLeftPx = 56.0f;
constexpr float kPaddingTopPx = 6.0f;
constexpr float kBorderLeftPx = 2.0f;
constexpr float kBorderTopPx = 1.0f;

// Owns a headless UIManager with the staged Roboto font and a configured ScriptTextArea.
class ScriptTextAreaHarness
{
public:
    bool Init(const std::string& text, float fontSizePx = kFontSizePx,
              float elementWidth = kElementWidth, WhiteSpace whiteSpace = WhiteSpace::Pre)
    {
        const std::vector<uint8_t> fontBytes = UITesting::LoadStagedFontBytes("Roboto-Regular.ttf");
        if (fontBytes.empty())
            return false;

        m_Manager = std::make_unique<UIManager>(nullptr);
        if (!m_Manager->SetDefaultFontBytes(fontBytes))
            return false;

        auto root = std::make_unique<UIElement>();
        auto area = std::make_unique<ScriptTextArea>();
        m_Area = area.get();
        root->AddChild(std::move(area));
        m_Manager->SetRoot(std::move(root));

        m_FontSizePx = fontSizePx;
        ResolvedStyle& style = m_Area->GetMutableResolvedStyle();
        style.Visual.FontSize = fontSizePx;
        style.Visual.WhiteSpace = whiteSpace;
        style.Layout.Padding = Box4{kPaddingTopPx, 0.0f, 0.0f, kPaddingLeftPx};
        style.Layout.BorderWidth = Box4{kBorderTopPx, 0.0f, 0.0f, kBorderLeftPx};

        UILayoutAccess::SetLastLayoutRect(*m_Area, kElementX, kElementY, elementWidth, kElementHeight);
        UILayoutAccess::SetLayoutPadding(*m_Area, style.Layout.Padding);

        m_Area->SetValue(text);
        m_Font = m_Manager->ResolveFontForStyle(m_Area->GetResolvedStyle());
        return m_Font != nullptr;
    }

    UIManager& Manager() { return *m_Manager; }
    ScriptTextArea& Area() { return *m_Area; }
    const ScriptTextArea& Area() const { return *m_Area; }

    float TextOriginX() const
    {
        return kElementX + kPaddingLeftPx + kBorderLeftPx;
    }

    float TextOriginY() const
    {
        return kElementY + kPaddingTopPx + kBorderTopPx;
    }

    float LineCenterY(int visualLine) const
    {
        const float lineAdvance = m_Area->GetLineAdvancePx();
        return TextOriginY() + (static_cast<float>(visualLine) + 0.5f) * lineAdvance;
    }

    std::vector<float> CaretMapForLine(std::string_view lineText) const
    {
        std::vector<float> caretMap;
        EXPECT_TRUE(m_Font->BuildCaretMapUtf8(lineText, m_FontSizePx, caretMap));
        return caretMap;
    }

    void PointerDown(float mouseX, float mouseY)
    {
        const ResolvedStyle& style = m_Area->GetResolvedStyle();
        static_cast<TextArea&>(*m_Area).OnPointerDown(
            mouseX, mouseY, kElementX, kElementY, kElementWidth, kElementHeight, style, m_Font);
    }

    void PointerDrag(float mouseX, float mouseY)
    {
        const ResolvedStyle& style = m_Area->GetResolvedStyle();
        static_cast<TextArea&>(*m_Area).OnPointerDrag(
            mouseX, mouseY, kElementX, kElementY, kElementWidth, kElementHeight, style, m_Font);
    }

    int CaretIndex() const { return m_Area->GetCaretIndex(); }
    int SelectionStart() const { return m_Area->GetSelectionStart(); }
    int SelectionEnd() const { return m_Area->GetSelectionEnd(); }

private:
    std::unique_ptr<UIManager> m_Manager;
    ScriptTextArea* m_Area = nullptr;
    Rendering::Text::FontAtlas* m_Font = nullptr;
    float m_FontSizePx = kFontSizePx;
};

int ClickAtLocalPosition(const std::string& text, float localX, int visualLine = 0, float fontSizePx = kFontSizePx)
{
    ScriptTextAreaHarness harness;
    EXPECT_TRUE(harness.Init(text, fontSizePx)) << "Roboto-Regular.ttf must be staged beside the test executable";
    harness.PointerDown(harness.TextOriginX() + localX, harness.LineCenterY(visualLine));
    return harness.CaretIndex();
}

TEST(ScriptTextAreaTests, ClickOnLeftAndRightHalvesOfEachCharacterSnapsToNearestCaret)
{
    const std::string text = "Update";
    ScriptTextAreaHarness reference;
    ASSERT_TRUE(reference.Init(text)) << "Roboto-Regular.ttf must be staged beside the test executable";
    const std::vector<float> caretMap = reference.CaretMapForLine(text);
    ASSERT_EQ(caretMap.size(), text.size() + 1u);

    for (size_t byteIndex = 0; byteIndex < text.size(); ++byteIndex)
    {
        SCOPED_TRACE(::testing::Message() << "byteIndex=" << byteIndex << " char=" << text[byteIndex]);
        const float leftEdge = caretMap[byteIndex];
        const float rightEdge = caretMap[byteIndex + 1u];
        ASSERT_GT(rightEdge, leftEdge);

        const float width = rightEdge - leftEdge;
        EXPECT_EQ(ClickAtLocalPosition(text, leftEdge + width * 0.25f), static_cast<int>(byteIndex));
        EXPECT_EQ(ClickAtLocalPosition(text, leftEdge + width * 0.75f), static_cast<int>(byteIndex + 1u));
    }
}

TEST(ScriptTextAreaTests, ClickAtExactCharacterMidpointFavorsEarlierCaret)
{
    const std::string text = "Update";
    ScriptTextAreaHarness reference;
    ASSERT_TRUE(reference.Init(text, kExactAtlasFontSizePx))
        << "Roboto-Regular.ttf must be staged beside the test executable";
    const std::vector<float> caretMap = reference.CaretMapForLine(text);
    ASSERT_EQ(caretMap.size(), text.size() + 1u);

    constexpr size_t kTargetIndex = 5u; // 'e' in "Update"
    const float leftEdge = caretMap[kTargetIndex];
    const float rightEdge = caretMap[kTargetIndex + 1u];
    const float midpoint = (leftEdge + rightEdge) * 0.5f;
    const float recoveredLocalX = (reference.TextOriginX() + midpoint) - reference.TextOriginX();
    ASSERT_EQ(std::fabs(recoveredLocalX - leftEdge), std::fabs(recoveredLocalX - rightEdge));

    EXPECT_EQ(ClickAtLocalPosition(text, midpoint, 0, kExactAtlasFontSizePx), static_cast<int>(kTargetIndex));
}

TEST(ScriptTextAreaTests, ClickBeforeLineStartPastLineEndAndOnEmptyLineClampsToSegmentBounds)
{
    const std::string singleLine = "Update";
    ScriptTextAreaHarness reference;
    ASSERT_TRUE(reference.Init(singleLine)) << "Roboto-Regular.ttf must be staged beside the test executable";
    const std::vector<float> caretMap = reference.CaretMapForLine(singleLine);
    ASSERT_EQ(caretMap.size(), singleLine.size() + 1u);

    EXPECT_EQ(ClickAtLocalPosition(singleLine, -12.0f), 0);
    EXPECT_EQ(ClickAtLocalPosition(singleLine, -kPaddingLeftPx - kBorderLeftPx - 10.0f), 0);
    EXPECT_EQ(ClickAtLocalPosition(singleLine, caretMap.back() + 60.0f), static_cast<int>(singleLine.size()));

    const std::string multilineWithEmpty = "first\n\nthird";
    EXPECT_EQ(ClickAtLocalPosition(multilineWithEmpty, 0.0f, 1), 6);
    EXPECT_EQ(ClickAtLocalPosition(multilineWithEmpty, 80.0f, 1), 6);

    EXPECT_EQ(ClickAtLocalPosition("", 0.0f), 0);
    EXPECT_EQ(ClickAtLocalPosition("", 40.0f), 0);
}

TEST(ScriptTextAreaTests, ClickAcrossMultiByteUtf8CharacterSnapsToCodePointBoundaries)
{
    // 'é' occupies UTF-8 bytes [1, 3): byte 1 is the lead byte and byte 2 is its continuation byte.
    const std::string text = "a\xC3\xA9 b";
    ScriptTextAreaHarness reference;
    ASSERT_TRUE(reference.Init(text)) << "Roboto-Regular.ttf must be staged beside the test executable";
    const std::vector<float> caretMap = reference.CaretMapForLine(text);
    ASSERT_EQ(caretMap.size(), text.size() + 1u);
    ASSERT_FLOAT_EQ(caretMap[1], caretMap[2]);
    ASSERT_GT(caretMap[3], caretMap[1]);

    const float glyphLeft = caretMap[1];
    const float glyphRight = caretMap[3];
    const float glyphWidth = glyphRight - glyphLeft;

    EXPECT_EQ(ClickAtLocalPosition(text, glyphLeft + glyphWidth * 0.25f), 1);
    EXPECT_EQ(ClickAtLocalPosition(text, glyphLeft + glyphWidth * 0.75f), 3);

    ScriptTextAreaHarness exactReference;
    ASSERT_TRUE(exactReference.Init(text, kExactAtlasFontSizePx));
    const std::vector<float> exactMap = exactReference.CaretMapForLine(text);
    ASSERT_EQ(exactMap.size(), text.size() + 1u);
    const float exactMidpoint = (exactMap[1] + exactMap[3]) * 0.5f;
    const float recoveredMidX = (exactReference.TextOriginX() + exactMidpoint) - exactReference.TextOriginX();
    ASSERT_EQ(std::fabs(recoveredMidX - exactMap[1]), std::fabs(recoveredMidX - exactMap[3]));
    EXPECT_EQ(ClickAtLocalPosition(text, exactMidpoint, 0, kExactAtlasFontSizePx), 1);

    const std::string trailingMultiByte = "a\xC3\xA9";
    const std::vector<float> trailingMap = reference.CaretMapForLine(trailingMultiByte);
    ASSERT_EQ(trailingMap.size(), trailingMultiByte.size() + 1u);
    EXPECT_EQ(ClickAtLocalPosition(trailingMultiByte, trailingMap.back() + 40.0f),
              static_cast<int>(trailingMultiByte.size()));
}

TEST(ScriptTextAreaTests, ClickOnSubsequentLineRespectsGutterPaddingAndNearestHalf)
{
    const std::string text = "alpha\nbeta";
    ScriptTextAreaHarness reference;
    ASSERT_TRUE(reference.Init(text)) << "Roboto-Regular.ttf must be staged beside the test executable";
    const std::vector<float> lineTwoMap = reference.CaretMapForLine("beta");
    ASSERT_EQ(lineTwoMap.size(), 5u);

    constexpr size_t kLineTwoOffset = 6u;
    constexpr size_t kLocalCharIndex = 2u; // 't' in "beta" (document byte 8)
    const float width = lineTwoMap[kLocalCharIndex + 1u] - lineTwoMap[kLocalCharIndex];
    ASSERT_GT(width, 0.0f);

    EXPECT_EQ(ClickAtLocalPosition(text, lineTwoMap[kLocalCharIndex] + width * 0.25f, 1),
              static_cast<int>(kLineTwoOffset + kLocalCharIndex));
    EXPECT_EQ(ClickAtLocalPosition(text, lineTwoMap[kLocalCharIndex] + width * 0.75f, 1),
              static_cast<int>(kLineTwoOffset + kLocalCharIndex + 1u));
}

TEST(ScriptTextAreaTests, DragSelectionSnapsAnchorAndActiveEndToNearestCarets)
{
    const std::string text = "UpdateValue";
    ScriptTextAreaHarness forward;
    ASSERT_TRUE(forward.Init(text)) << "Roboto-Regular.ttf must be staged beside the test executable";
    const std::vector<float> caretMap = forward.CaretMapForLine(text);
    ASSERT_EQ(caretMap.size(), text.size() + 1u);

    const float originX = forward.TextOriginX();
    const float lineY = forward.LineCenterY(0);

    // Press in the left half of 'd' (byte 2), then drag to the left and right halves of 'V' (byte 6).
    const float startX = originX + caretMap[2] + (caretMap[3] - caretMap[2]) * 0.25f;
    const float leftOfV = originX + caretMap[6] + (caretMap[7] - caretMap[6]) * 0.25f;
    const float rightOfV = originX + caretMap[6] + (caretMap[7] - caretMap[6]) * 0.75f;

    forward.PointerDown(startX, lineY);
    EXPECT_EQ(forward.CaretIndex(), 2);

    forward.PointerDrag(leftOfV, lineY);
    EXPECT_EQ(forward.SelectionStart(), 2);
    EXPECT_EQ(forward.SelectionEnd(), 6);
    EXPECT_EQ(forward.CaretIndex(), 6);

    forward.PointerDrag(rightOfV, lineY);
    EXPECT_EQ(forward.SelectionStart(), 2);
    EXPECT_EQ(forward.SelectionEnd(), 7);
    EXPECT_EQ(forward.CaretIndex(), 7);

    // Backward drag: press in the right half of 'e' (byte 5 -> caret 6) and drag to the left half of 'p' (byte 1).
    ScriptTextAreaHarness backward;
    ASSERT_TRUE(backward.Init(text));
    const float backStartX = originX + caretMap[5] + (caretMap[6] - caretMap[5]) * 0.75f;
    const float backEndX = originX + caretMap[1] + (caretMap[2] - caretMap[1]) * 0.25f;

    backward.PointerDown(backStartX, lineY);
    EXPECT_EQ(backward.CaretIndex(), 6);

    backward.PointerDrag(backEndX, lineY);
    EXPECT_EQ(backward.SelectionStart(), 6);
    EXPECT_EQ(backward.SelectionEnd(), 1);
    EXPECT_EQ(backward.CaretIndex(), 1);
}

// The person holds Space and then Enter. Each repeat writes one more, as the system sends them.
TEST(ScriptTextAreaTests, AHeldSpaceAndAHeldEnterWriteOneForEachRepeat)
{
    ScriptTextAreaHarness harness;
    ASSERT_TRUE(harness.Init(""));
    UIManager& ui = harness.Manager();
    ui.FocusElement(&harness.Area());
    for (const int action : {Input::kKeyActionPress, Input::kKeyActionRepeat, Input::kKeyActionRepeat})
    {
        EXPECT_TRUE(ui.OnKey(Input::kKeyCode_Space, action, 0));
        ui.OnChar(' ');
    }
    ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionRelease, 0);
    EXPECT_EQ(harness.Area().GetValue(), "   ");

    harness.Area().SetValue("");
    for (const int action : {Input::kKeyActionPress, Input::kKeyActionRepeat, Input::kKeyActionRepeat})
        EXPECT_TRUE(ui.OnKey(Input::kKeyCode_Enter, action, 0));
    EXPECT_EQ(harness.Area().GetValue(), "\n\n\n");
}

TEST(ScriptTextAreaTests, VisualLineAndLocalRectMapLineBreaksAndEmptyLinesToOwnLine)
{
    const std::string text = "alpha\n\nbeta\ngamma";
    ScriptTextAreaHarness harness;
    ASSERT_TRUE(harness.Init(text)) << "Roboto-Regular.ttf must be staged beside the test executable";

    const float lineAdvance = harness.Area().GetLineAdvancePx();
    ASSERT_GT(lineAdvance, 0.0f);
    const float localOriginX = kPaddingLeftPx + kBorderLeftPx;
    const float localOriginY = kPaddingTopPx + kBorderTopPx;
    const std::vector<float> alphaMap = harness.CaretMapForLine("alpha");
    const std::vector<float> betaMap = harness.CaretMapForLine("beta");
    ASSERT_FALSE(alphaMap.empty());
    ASSERT_FALSE(betaMap.empty());

    size_t segStart = 999u;
    EXPECT_EQ(harness.Area().GetVisualLineForBytePos(5u, &segStart), 0u);
    EXPECT_EQ(segStart, 0u);
    EXPECT_EQ(harness.Area().GetVisualLineForBytePos(6u, &segStart), 1u);
    EXPECT_EQ(segStart, 6u);
    EXPECT_EQ(harness.Area().GetVisualLineForBytePos(11u, &segStart), 2u);
    EXPECT_EQ(segStart, 7u);
    EXPECT_EQ(harness.Area().GetVisualLineForBytePos(12u, &segStart), 3u);
    EXPECT_EQ(segStart, 12u);
    EXPECT_EQ(harness.Area().GetVisualLineForBytePos(text.size(), &segStart), 3u);
    EXPECT_EQ(segStart, 12u);

    float rectX = 0.0f;
    float rectY = 0.0f;
    float rectHeight = 0.0f;
    ASSERT_TRUE(harness.Area().GetBytePositionLocalRect(5u, rectX, rectY, rectHeight));
    EXPECT_NEAR(rectX, localOriginX + alphaMap.back(), 0.5f);
    EXPECT_NEAR(rectY, localOriginY + 0.0f * lineAdvance, 0.5f);
    EXPECT_NEAR(rectHeight, lineAdvance, 0.5f);

    ASSERT_TRUE(harness.Area().GetBytePositionLocalRect(6u, rectX, rectY, rectHeight));
    EXPECT_NEAR(rectX, localOriginX, 0.5f);
    EXPECT_NEAR(rectY, localOriginY + 1.0f * lineAdvance, 0.5f);
    EXPECT_NEAR(rectHeight, lineAdvance, 0.5f);

    ASSERT_TRUE(harness.Area().GetBytePositionLocalRect(11u, rectX, rectY, rectHeight));
    EXPECT_NEAR(rectX, localOriginX + betaMap.back(), 0.5f);
    EXPECT_NEAR(rectY, localOriginY + 2.0f * lineAdvance, 0.5f);
    EXPECT_NEAR(rectHeight, lineAdvance, 0.5f);

    // Empty first line: byte 0 is its own line break and must map to visual line 0.
    ScriptTextAreaHarness emptyFirst;
    ASSERT_TRUE(emptyFirst.Init("\nsecond\nthird"));
    EXPECT_EQ(emptyFirst.Area().GetVisualLineForBytePos(0u, &segStart), 0u);
    EXPECT_EQ(segStart, 0u);
    ASSERT_TRUE(emptyFirst.Area().GetBytePositionLocalRect(0u, rectX, rectY, rectHeight));
    EXPECT_NEAR(rectX, localOriginX, 0.5f);
    EXPECT_NEAR(rectY, localOriginY, 0.5f);

    // CRLF line endings: both '\r' and '\n' belong to the line they terminate, including empty lines.
    ScriptTextAreaHarness crlf;
    ASSERT_TRUE(crlf.Init("alpha\r\n\r\ngamma"));
    EXPECT_EQ(crlf.Area().GetVisualLineForBytePos(5u, &segStart), 0u);
    EXPECT_EQ(segStart, 0u);
    EXPECT_EQ(crlf.Area().GetVisualLineForBytePos(6u, &segStart), 0u);
    EXPECT_EQ(segStart, 0u);
    EXPECT_EQ(crlf.Area().GetVisualLineForBytePos(7u, &segStart), 1u);
    EXPECT_EQ(segStart, 7u);
    EXPECT_EQ(crlf.Area().GetVisualLineForBytePos(8u, &segStart), 1u);
    EXPECT_EQ(segStart, 7u);
    EXPECT_EQ(crlf.Area().GetVisualLineForBytePos(9u, &segStart), 2u);
    EXPECT_EQ(segStart, 9u);

    // Wrapped non-last line: its '\n' maps to the last wrapped visual segment of that line.
    const std::string wrappedText = "alpha beta gamma delta\nsecond\nthird";
    const size_t wrappedLineBreak = wrappedText.find('\n');
    ASSERT_EQ(wrappedLineBreak, 22u);
    ScriptTextAreaHarness wrapped;
    ASSERT_TRUE(wrapped.Init(wrappedText, kFontSizePx, localOriginX + 110.0f, WhiteSpace::Normal));
    const size_t secondLineVisual = wrapped.Area().GetVisualLineForBytePos(wrappedLineBreak + 1u);
    ASSERT_GE(secondLineVisual, 2u);
    const size_t expectedLastWrappedSegment = secondLineVisual - 1u;
    EXPECT_EQ(wrapped.Area().GetVisualLineForBytePos(wrappedLineBreak, &segStart), expectedLastWrappedSegment);
    EXPECT_GT(segStart, 0u);
    EXPECT_LT(segStart, wrappedLineBreak);
    ASSERT_TRUE(wrapped.Area().GetBytePositionLocalRect(wrappedLineBreak, rectX, rectY, rectHeight));
    EXPECT_NEAR(rectY, localOriginY + static_cast<float>(expectedLastWrappedSegment) * wrapped.Area().GetLineAdvancePx(), 0.5f);
}

} // namespace
} // namespace GameEngine::Editor
