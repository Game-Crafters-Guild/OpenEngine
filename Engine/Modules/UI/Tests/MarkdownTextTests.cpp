#include <gtest/gtest.h>

#include "FixedScalePlatform.h"
#include "IsolatedUIFixture.h"
#include "UIRgTestHarness.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Types/FormatNumber.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/MarkdownText.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Internal/TextSelectionAccess.h"
#include "UI/TextSelection.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/StyleProperties.h"
#include "UI/UIStyle.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

void CollectLabels(const UIElement& root, std::vector<const Label*>& out)
{
    if (const auto* label = dynamic_cast<const Label*>(&root))
        out.push_back(label);
    for (const auto& child : root.GetChildren())
        if (child)
            CollectLabels(*child, out);
}

// Every word label's text under `root`, in reading order: what the reader sees of the text.
std::string ShownText(const UIElement& root)
{
    std::vector<const Label*> labels;
    CollectLabels(root, labels);
    std::string text;
    for (const Label* label : labels)
        if (label->HasClass("markdown-word") || label->HasClass("markdown-code-text"))
            text += label->GetText();
    return text;
}

Label* LabelWithText(const UIElement& root, const std::string& text)
{
    std::vector<const Label*> labels;
    CollectLabels(root, labels);
    for (const Label* label : labels)
        if (label->GetText() == text)
            return const_cast<Label*>(label);
    return nullptr;
}

const UIElement* FindByClass(const UIElement& root, const std::string& cls)
{
    if (root.HasClass(cls))
        return &root;
    for (const auto& child : root.GetChildren())
        if (const UIElement* found = child ? FindByClass(*child, cls) : nullptr)
            return found;
    return nullptr;
}

const UIElement& Block(const MarkdownText& text, size_t index)
{
    return *text.GetChildren().at(index);
}

void Send(UIElement& target, EventId id)
{
    UIEvent event{};
    event.Id = id;
    event.Button = 0;
    event.Target = &target;
    event.CurrentTarget = &target;
    target.DispatchEvent(event);
}

} // namespace

// The reply from issue #3436 as the panel shows it: one block per Markdown block, the words
// without their markup, each word's look as a class the default sheet draws.
TEST(MarkdownTextTests, EachBlockIsOneChildAndTheWordsCarryTheirLookNotTheirMarkup)
{
    MarkdownText text;
    text.SetMarkdown("## Done\n"
                     "I placed **Lantern_01** with `intensity` 2.\n"
                     "- first\n"
                     "  - nested\n"
                     "```cpp\nlong line of code\n```");

    ASSERT_EQ(text.GetChildren().size(), 5u);
    EXPECT_TRUE(Block(text, 0).HasClass("markdown-heading"));
    EXPECT_TRUE(Block(text, 0).HasClass("markdown-heading-2"));
    EXPECT_TRUE(Block(text, 1).HasClass("markdown-paragraph"));
    EXPECT_TRUE(Block(text, 2).HasClass("markdown-list-item"));
    EXPECT_FALSE(Block(text, 2).HasClass("markdown-list-item-nested"));
    EXPECT_TRUE(Block(text, 3).HasClass("markdown-list-item-nested"));
    EXPECT_TRUE(Block(text, 4).HasClass("markdown-code-block"));
    for (size_t index = 0; index < 5; ++index)
        EXPECT_TRUE(Block(text, index).HasClass("markdown-block")) << index;

    EXPECT_EQ(ShownText(Block(text, 1)), "I placed Lantern_01 with intensity 2.");
    const std::string shown = ShownText(text);
    EXPECT_EQ(shown.find('*'), std::string::npos) << shown;
    EXPECT_EQ(shown.find('`'), std::string::npos) << shown;
    EXPECT_EQ(shown.find('#'), std::string::npos) << shown;

    const Label* strong = LabelWithText(text, "Lantern_01 ");
    ASSERT_NE(strong, nullptr) << "a word keeps the space after it";
    EXPECT_TRUE(strong->HasClass("markdown-word"));
    EXPECT_TRUE(strong->HasClass("markdown-strong"));
    const Label* code = LabelWithText(text, "intensity");
    ASSERT_NE(code, nullptr) << "the space after code stays outside its tint";
    EXPECT_TRUE(code->HasClass("markdown-code"));
    EXPECT_FALSE(code->HasClass("markdown-strong"));

    EXPECT_NE(FindByClass(Block(text, 2), "markdown-bullet"), nullptr) << "a first-level item has a filled dot";
    EXPECT_EQ(FindByClass(Block(text, 2), "markdown-bullet-nested"), nullptr);
    EXPECT_NE(FindByClass(Block(text, 3), "markdown-bullet-nested"), nullptr) << "a nested item has a ring";

    const UIElement& codeBlock = Block(text, 4);
    ASSERT_EQ(codeBlock.GetChildren().size(), 2u) << "a header, then the code";
    EXPECT_TRUE(codeBlock.GetChildren()[0]->HasClass("markdown-code-header"));
    EXPECT_NE(LabelWithText(*codeBlock.GetChildren()[0], "cpp"), nullptr) << "the header names the language";
    EXPECT_NE(dynamic_cast<const ScrollView*>(codeBlock.GetChildren()[1].get()), nullptr)
        << "code scrolls sideways rather than wrapping";
    const Label* codeText = LabelWithText(codeBlock, "long line of code");
    ASSERT_NE(codeText, nullptr);
    EXPECT_TRUE(codeText->HasClass("markdown-code-text"));
}

// A word whose look changes inside it is one group, so a line never breaks between a bold
// name and the comma after it; a hard break is a full-width break between the words.
TEST(MarkdownTextTests, AWordWithTwoLooksIsOneGroupAndAHardBreakBreaksTheLine)
{
    MarkdownText text;
    text.SetMarkdown("**Lantern_01**, then  \nthe torch");
    ASSERT_EQ(text.GetChildren().size(), 1u);
    const UIElement& flow = Block(text, 0);
    ASSERT_EQ(flow.GetChildren().size(), 5u);
    const UIElement& group = *flow.GetChildren()[0];
    EXPECT_TRUE(group.HasClass("markdown-word-group"));
    ASSERT_EQ(group.GetChildren().size(), 2u);
    EXPECT_EQ(static_cast<const Label&>(*group.GetChildren()[0]).GetText(), "Lantern_01");
    EXPECT_TRUE(group.GetChildren()[0]->HasClass("markdown-strong"));
    EXPECT_EQ(static_cast<const Label&>(*group.GetChildren()[1]).GetText(), ", ");
    EXPECT_FALSE(group.GetChildren()[1]->HasClass("markdown-strong"));
    EXPECT_EQ(static_cast<const Label&>(*flow.GetChildren()[1]).GetText(), "then");
    EXPECT_TRUE(flow.GetChildren()[2]->HasClass("markdown-break"));
}

// A code span is one piece, spaces and all: its tint is one chip, never one per word.
TEST(MarkdownTextTests, ACodeSpanIsOnePieceWithItsSpaces)
{
    MarkdownText text;
    text.SetMarkdown("run `set_play_mode enter` now");
    const Label* code = LabelWithText(text, "set_play_mode enter");
    ASSERT_NE(code, nullptr);
    EXPECT_TRUE(code->HasClass("markdown-code"));
    EXPECT_EQ(ShownText(text), "run set_play_mode enter now");
}

// A long word breaks after a comma, but not after a thousands comma between two ASCII digits. The bytes of
// another script's digit (U+0661, U+0662) are not ASCII digits, so the comma between them is a break point.
TEST(MarkdownTextTests, ALongWordKeepsACommaBetweenTwoAsciiDigitsAndBreaksAtAnyOtherComma)
{
    MarkdownText text;
    text.SetMarkdown("1,024,000,abcdefghijklmnop \xD9\xA1,\xD9\xA2"
                     "abcdefghijklmnopq");
    EXPECT_NE(LabelWithText(text, "1,024,000,"), nullptr) << ShownText(text);
    EXPECT_NE(LabelWithText(text, "abcdefghijklmnop "), nullptr) << ShownText(text);
    EXPECT_NE(LabelWithText(text, "\xD9\xA1,"), nullptr) << ShownText(text);
    EXPECT_NE(LabelWithText(text, "\xD9\xA2"
                                  "abcdefghijklmnopq"),
              nullptr)
        << ShownText(text);
}

// An emphasized word carries the class the control names for it, which a host reads to find it.
TEST(MarkdownTextTests, AnEmphasizedWordCarriesTheEmphasisClass)
{
    MarkdownText text;
    text.SetMarkdown("and *2 more*.");
    const Label* emphasized = LabelWithText(text, "2 ");
    const Label* plain = LabelWithText(text, "and ");
    ASSERT_NE(emphasized, nullptr) << ShownText(text);
    ASSERT_NE(plain, nullptr) << ShownText(text);
    EXPECT_TRUE(emphasized->HasClass(MarkdownText::kEmphasisClass));
    EXPECT_FALSE(plain->HasClass(MarkdownText::kEmphasisClass));
}

// Only a web address is a link: it is styled and named in its tooltip, and hovering any word
// of it lights every word of that link (and no other); any other address is its text alone.
TEST(MarkdownTextTests, OnlyWebAddressesBecomeLinksAndAHoverLightsTheWholeLink)
{
    MarkdownText text;
    text.SetMarkdown("[the lighting guide](https://example.com) and [docs](https://example.org) and "
                     "[file](file:///C:/x.txt)");
    Label* the = LabelWithText(text, "the ");
    Label* guide = LabelWithText(text, "guide");
    Label* docs = LabelWithText(text, "docs");
    ASSERT_TRUE(the && guide && docs);
    EXPECT_TRUE(guide->HasClass("markdown-link"));
    EXPECT_EQ(guide->GetTooltip(), "Open https://example.com in the browser");
    const Label* space = LabelWithText(text, " ");
    ASSERT_NE(space, nullptr) << "the space after a link is a piece of its own";
    EXPECT_FALSE(space->HasClass("markdown-link")) << "so the underline stops at the link's last letter";

    Send(*the, kEventMouseEnter);
    EXPECT_TRUE(the->HasClass("markdown-link-hover"));
    EXPECT_TRUE(guide->HasClass("markdown-link-hover")) << "the whole link lights";
    EXPECT_FALSE(docs->HasClass("markdown-link-hover")) << "another link does not";
    Send(*the, kEventMouseLeave);
    EXPECT_FALSE(guide->HasClass("markdown-link-hover"));

    const Label* file = LabelWithText(text, "file");
    ASSERT_NE(file, nullptr);
    EXPECT_FALSE(file->HasClass("markdown-link"));
    EXPECT_TRUE(file->GetTooltip().empty());
}

// The space above each block follows from the block before it: none above the first, little
// under a heading, a small step between items of one list, a block gap between two lists of
// different kinds and between paragraphs.
TEST(MarkdownTextTests, TheSpaceAboveABlockFollowsTheBlockBeforeIt)
{
    MarkdownText text;
    text.SetMarkdown("# Title\nFirst.\n\nSecond.\n- a\n- b\n1. one\n2. two");
    // Heading, two paragraphs, two bulleted items, two numbered items.
    ASSERT_EQ(text.GetChildren().size(), 7u);
    EXPECT_TRUE(Block(text, 0).HasClass("markdown-block-first"));
    EXPECT_TRUE(Block(text, 1).HasClass("markdown-after-heading"));
    for (const char* cls : {"markdown-block-first", "markdown-after-heading", "markdown-list-continued"})
    {
        EXPECT_FALSE(Block(text, 2).HasClass(cls)) << "paragraph after paragraph: " << cls;
        EXPECT_FALSE(Block(text, 3).HasClass(cls)) << "list after paragraph: " << cls;
        EXPECT_FALSE(Block(text, 5).HasClass(cls)) << "numbered list after bulleted: " << cls;
    }
    EXPECT_TRUE(Block(text, 4).HasClass("markdown-list-continued"));
    EXPECT_TRUE(Block(text, 6).HasClass("markdown-list-continued"));
}

// A code block's Copy puts the code on the UI's clipboard and says so until the pointer
// leaves the button.
TEST(MarkdownTextTests, CopyPutsTheCodeOnTheClipboard)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    UITesting::FixedScalePlatform platform(1.0f);
    UIManager ui(device);
    ui.SetPlatform(&platform);
    auto root = std::make_unique<UIElement>();
    auto owned = std::make_unique<MarkdownText>();
    MarkdownText* text = owned.get();
    root->AddChild(std::move(owned));
    ui.SetRoot(std::move(root));
    text->SetMarkdown("```\nset_play_mode enter\nsave_scene\n```");

    auto* copy = const_cast<Button*>(dynamic_cast<const Button*>(FindByClass(*text, "markdown-code-copy")));
    ASSERT_NE(copy, nullptr);
    EXPECT_EQ(copy->GetText(), "Copy");
    Send(*copy, kEventButtonClick);
    EXPECT_EQ(platform.GetClipboardText(), "set_play_mode enter\nsave_scene");
    EXPECT_EQ(copy->GetText(), "Copied");
    Send(*copy, kEventMouseLeave);
    EXPECT_EQ(copy->GetText(), "Copy");
}

// A streamed reply grows at its end: the blocks before the first one that changed keep their
// elements, and only the rest is rebuilt.
TEST(MarkdownTextTests, GrowingTextRebuildsOnlyFromTheFirstChangedBlock)
{
    MarkdownText text;
    text.SetMarkdown("# Title\n\nFirst paragraph.\n\nSecond par");
    ASSERT_EQ(text.GetChildren().size(), 3u);
    // A mark on each element: a kept element still carries it, a rebuilt one does not (an
    // address cannot tell them apart, since a new element may reuse a freed one's).
    for (const auto& child : text.GetChildren())
        child->AddClass("probe-built-first");
    const UIElement* title = text.GetChildren()[0].get();
    const UIElement* first = text.GetChildren()[1].get();

    text.SetMarkdown("# Title\n\nFirst paragraph.\n\nSecond paragraph.\n\n- item");
    ASSERT_EQ(text.GetChildren().size(), 4u);
    EXPECT_EQ(text.GetChildren()[0].get(), title);
    EXPECT_EQ(text.GetChildren()[1].get(), first);
    EXPECT_TRUE(text.GetChildren()[1]->HasClass("probe-built-first"));
    EXPECT_FALSE(text.GetChildren()[2]->HasClass("probe-built-first")) << "the changed block is rebuilt";
    EXPECT_EQ(ShownText(*text.GetChildren()[2]), "Second paragraph.");
    EXPECT_TRUE(text.GetChildren()[3]->HasClass("markdown-list-item"));

    text.SetMarkdown("Replaced");
    ASSERT_EQ(text.GetChildren().size(), 1u);
    EXPECT_EQ(ShownText(text), "Replaced");
}

namespace
{
// The element tree under `root` as text: classes and label text, one line per element.
void Dump(const UIElement& element, std::string& out, int depth)
{
    out += std::string(static_cast<size_t>(depth), ' ');
    for (const std::string& cls : element.GetClasses())
        out += cls + ".";
    if (const auto* label = dynamic_cast<const Label*>(&element))
        out += "[" + label->GetText() + "]";
    out += "\n";
    for (const auto& child : element.GetChildren())
        if (child)
            Dump(*child, out, depth + 1);
}

std::string DumpOf(const MarkdownText& text)
{
    std::string out;
    for (const auto& child : text.GetChildren())
        if (child)
            Dump(*child, out, 0);
    return out;
}
} // namespace

// Text set piece by piece, as a reply streams, ends as the same elements as the whole text
// set once: a marker split across deltas, a split UTF-8 sequence, a fence opened three deltas
// back, a setext underline and a table delimiter row that arrive late (each changes a block
// already built).
TEST(MarkdownTextTests, StreamedDeltasEqualTheOneShotParse)
{
    const std::vector<std::vector<std::string>> streams = {
        {"I placed **Lantern_0", "1** at the gate."},
        {"caf\xC3", "\xA9 is warm. \xE2\x82", "\xAC 5"},
        {"Intro text.\n\n``", "`cpp\nint x = 1;\n", "int y;\n", "```\n\nAfter **bold**.\n\n- item"},
        {"# Title\n\nPara one\n", "===\n\nnext"},
        {"| a | b |\n", "|---|---|\n| 1 | 2 |\n\nafter"},
    };
    for (const auto& deltas : streams)
    {
        MarkdownText streamed;
        std::string text;
        for (const std::string& delta : deltas)
        {
            text += delta;
            streamed.SetMarkdown(text);
        }
        MarkdownText once;
        once.SetMarkdown(text);
        EXPECT_EQ(DumpOf(streamed), DumpOf(once)) << "stream: " << text;
    }
}

namespace
{

// A reply in every kind of block a selection crosses: a paragraph with a strong word and inline
// code, a numbered list, a bulleted list and a code block.
constexpr char kReply[] = "Run **Build** with `-j`.\n\n1. first step\n2. second\n\n- a bullet\n\n```\nlet x = 1;\n```";
// What a reader copies from all of it: no marks, no bullet, the numbers kept.
constexpr char kReplyCopied[] = "Run Build with -j.\n\n1. first step\n2. second\n\na bullet\n\nlet x = 1;";

constexpr char kReplyXml[] = R"(<uielement id="root"><MarkdownText id="reply"/></uielement>)";
// A pure red selection, so a fill is known by its color alone.
constexpr char kReplyCss[] = R"(
#root { display: flex; flex-direction: column; width: 600px; height: 500px; selection-color: #ff0000; }
#reply { width: 560px; font-family: Roboto; font-size: 14px; color: #ffffff; }
)";

constexpr int kKeyPress = 1;
constexpr int kKeyRelease = 0;

bool IsSelectionFill(const UI::UIPrimitive& primitive)
{
    VisualStyle red;
    red.SelectionColor = 0xFFFF0000u;
    return UI::GetMode(primitive.ModeAndFlags) == UI::PrimitiveMode::Rect &&
           (primitive.FillColor == UI::PackedTextSelectionFill(red, true) ||
            primitive.FillColor == UI::PackedTextSelectionFill(red, false));
}

std::vector<UI::UIPrimitive> PrimitivesOf(const UITesting::IsolatedUIFixture& fixture, const UIElement& element)
{
    std::vector<UI::UIPrimitive> primitives;
    for (uint16_t index = 0;; ++index)
    {
        const UI::UIPrimitive* primitive = fixture.Manager().PeekPrimitiveForTesting(element, index);
        if (!primitive)
            break;
        primitives.push_back(*primitive);
    }
    return primitives;
}

size_t CountSelectionFills(const UITesting::IsolatedUIFixture& fixture, const UIElement& root)
{
    std::vector<const Label*> labels;
    CollectLabels(root, labels);
    size_t fills = 0;
    for (const Label* label : labels)
        for (const UI::UIPrimitive& primitive : PrimitivesOf(fixture, *label))
            fills += IsSelectionFill(primitive) ? 1 : 0;
    return fills;
}

// The labels that hold a share of a selection to paint: the only selection work a label does in
// paint is gated on that share.
size_t CountLabelsWithASelection(const UIElement& root)
{
    std::vector<const Label*> labels;
    CollectLabels(root, labels);
    size_t selected = 0;
    for (const Label* label : labels)
    {
        const TextSegmentation::ByteRange paint = UITextSelectionAccess::SelectedBytes(*label);
        selected += paint.Begin < paint.End ? 1 : 0;
    }
    return selected;
}

struct WindowPoint
{
    float X = 0.0f;
    float Y = 0.0f;
};

WindowPoint StartOf(const UIElement& label)
{
    return {label.GetLayoutX() + 0.5f, label.GetLayoutY() + label.GetLayoutHeight() * 0.5f};
}

WindowPoint EndOf(const UIElement& label)
{
    return {label.GetLayoutX() + label.GetLayoutWidth() + 1.0f, label.GetLayoutY() + label.GetLayoutHeight() * 0.5f};
}

void Press(UITesting::IsolatedUIFixture& fixture, WindowPoint at)
{
    fixture.Manager().OnMouseMove(at.X, at.Y);
    fixture.StepFrame();
    fixture.Manager().OnMouseButton(0, true);
    fixture.StepFrame();
}

void Release(UITesting::IsolatedUIFixture& fixture)
{
    fixture.Manager().OnMouseButton(0, false);
    fixture.Settle();
}

void Drag(UITesting::IsolatedUIFixture& fixture, WindowPoint from, WindowPoint to)
{
    Press(fixture, from);
    fixture.Manager().OnMouseMove((from.X + to.X) * 0.5f, (from.Y + to.Y) * 0.5f);
    fixture.StepFrame();
    fixture.Manager().OnMouseMove(to.X, to.Y);
    fixture.StepFrame();
    Release(fixture);
}

void Chord(UITesting::IsolatedUIFixture& fixture, int key, int mods)
{
    fixture.Manager().OnKey(key, kKeyPress, mods);
    fixture.Manager().OnKey(key, kKeyRelease, mods);
    fixture.Settle();
}

// What Ctrl+C puts on the clipboard now; empty when it copies nothing.
std::string CopyNow(UITesting::IsolatedUIFixture& fixture)
{
    fixture.Manager().GetPlatform()->SetClipboardText("");
    Chord(fixture, Input::kKeyCode_C, Input::kModControl);
    return fixture.Manager().GetPlatform()->GetClipboardText();
}

// Builds the reply with `extraCss` after the test's sheet.
MarkdownText* BuildStyledReply(UITesting::IsolatedUIFixture& fixture, float contentScale, const char* markdown,
                               const std::string& extraCss)
{
    if (!fixture.Build(contentScale, kReplyXml, std::string(kReplyCss) + extraCss))
        return nullptr;
    auto* reply = dynamic_cast<MarkdownText*>(fixture.Element("reply"));
    if (!reply)
        return nullptr;
    reply->SetMarkdown(markdown);
    fixture.Settle();
    return reply;
}

MarkdownText* BuildReply(UITesting::IsolatedUIFixture& fixture, float contentScale, const char* markdown)
{
    return BuildStyledReply(fixture, contentScale, markdown, "");
}

} // namespace

// A drag from the first word to the end of the code block selects across a paragraph, inline code,
// both lists and the code, and Ctrl+C copies the text as it reads, without the Markdown marks. At
// content scales 1, 1.25 and 2 the highlight lies under the glyphs it covers.
TEST(MarkdownTextTests, ADragSelectsAcrossBlocksAndCopiesThePlainText)
{
    for (const float scale : {1.0f, 1.25f, 2.0f})
    {
        UITesting::IsolatedUIFixture fixture;
        MarkdownText* reply = BuildReply(fixture, scale, kReply);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "Device init failed";
        ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
        Label* first = LabelWithText(*reply, "Run ");
        auto* code = dynamic_cast<const Label*>(FindByClass(*reply, "markdown-code-text"));
        ASSERT_NE(first, nullptr);
        ASSERT_NE(code, nullptr);

        Drag(fixture, StartOf(*first), EndOf(*code));

        EXPECT_EQ(CopyNow(fixture), kReplyCopied) << "scale " << scale;
        const std::vector<UI::UIPrimitive> drawn = PrimitivesOf(fixture, *first);
        ASSERT_GE(drawn.size(), 2u) << "scale " << scale;
        EXPECT_TRUE(IsSelectionFill(drawn.front())) << "the fill comes before the glyphs, under them; scale " << scale;
        float inkLeft = drawn[1].X;
        float inkRight = drawn[1].X + drawn[1].W;
        for (size_t index = 1; index < drawn.size(); ++index)
        {
            inkLeft = std::min(inkLeft, drawn[index].X);
            inkRight = std::max(inkRight, drawn[index].X + drawn[index].W);
        }
        EXPECT_LE(drawn.front().X, inkLeft + 1.0f) << "the fill starts at the word; scale " << scale;
        EXPECT_GE(drawn.front().X + drawn.front().W, inkRight - 1.0f) << "the fill covers the word; scale " << scale;
        const std::vector<UI::UIPrimitive> codeDrawn = PrimitivesOf(fixture, *code);
        EXPECT_TRUE(std::any_of(codeDrawn.begin(), codeDrawn.end(), IsSelectionFill))
            << "the code block is filled too; scale " << scale;
    }
}

// A click with no drag is the word's: its release reaches the label under the pointer (a link opens
// on it) and selects nothing. A drag's release is the selection's and reaches no word.
TEST(MarkdownTextTests, AClickReachesTheWordAndADragDoesNot)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, kReply);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* word = LabelWithText(*reply, "Run ");
    Label* later = LabelWithText(*reply, "with ");
    ASSERT_NE(word, nullptr);
    ASSERT_NE(later, nullptr);
    int releases = 0;
    word->RegisterEventHandler(kEventMouseUp, [&releases](UIEvent&) { ++releases; });

    Press(fixture, StartOf(*word));
    Release(fixture);
    EXPECT_EQ(releases, 1) << "the click reached the word";
    EXPECT_EQ(CopyNow(fixture), "") << "a click selects nothing";

    Drag(fixture, StartOf(*word), EndOf(*later));
    EXPECT_EQ(releases, 1) << "the drag's release reached the word";
    EXPECT_EQ(CopyNow(fixture), "Run Build with ");
}

// A selection on the start of a reply stays while the reply grows at its end, and goes when the
// start it covered changes.
TEST(MarkdownTextTests, ASelectionOnTheStartStaysWhileTheTextGrows)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, "Alpha beta gamma");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* alpha = LabelWithText(*reply, "Alpha ");
    Label* beta = LabelWithText(*reply, "beta ");
    ASSERT_NE(alpha, nullptr);
    ASSERT_NE(beta, nullptr);
    Drag(fixture, StartOf(*alpha), EndOf(*beta));
    ASSERT_EQ(CopyNow(fixture), "Alpha beta ");

    reply->SetMarkdown("Alpha beta gamma delta\n\nA second paragraph.");
    fixture.Settle();
    EXPECT_EQ(CopyNow(fixture), "Alpha beta ") << "the text grew at its end";
    EXPECT_GT(CountSelectionFills(fixture, *reply), 0u) << "the rebuilt words still show the selection";

    reply->SetMarkdown("Another start");
    fixture.Settle();
    EXPECT_EQ(CopyNow(fixture), "") << "the selected start changed";
}

// Ctrl+A after a click selects all of the text the click focused; Escape collapses the selection.
TEST(MarkdownTextTests, SelectAllTakesTheFocusedTextAndEscapeCollapsesIt)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, kReply);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* word = LabelWithText(*reply, "second");
    ASSERT_NE(word, nullptr);
    Press(fixture, StartOf(*word));
    Release(fixture);

    Chord(fixture, Input::kKeyCode_A, Input::kModControl);
    EXPECT_EQ(CopyNow(fixture), kReplyCopied);
    Chord(fixture, Input::kKeyCode_Escape, 0);
    EXPECT_EQ(CopyNow(fixture), "") << "Escape collapsed the selection";
}

// A text with no selection does no selection work in paint: no label holds a share to paint and no
// fill is drawn. Selecting all gives the labels their shares; collapsing takes them back.
TEST(MarkdownTextTests, ATextWithNoSelectionDoesNoSelectionWork)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, kReply);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    EXPECT_EQ(CountLabelsWithASelection(*reply), 0u);
    EXPECT_EQ(CountSelectionFills(fixture, *reply), 0u);

    Label* word = LabelWithText(*reply, "second");
    ASSERT_NE(word, nullptr);
    Press(fixture, StartOf(*word));
    Release(fixture);
    EXPECT_EQ(CountLabelsWithASelection(*reply), 0u) << "a click selects nothing";
    Chord(fixture, Input::kKeyCode_A, Input::kModControl);
    EXPECT_GT(CountLabelsWithASelection(*reply), 0u) << "the instrument reads a selection";
    EXPECT_GT(CountSelectionFills(fixture, *reply), 0u);
    Chord(fixture, Input::kKeyCode_Escape, 0);
    EXPECT_EQ(CountLabelsWithASelection(*reply), 0u);
    EXPECT_EQ(CountSelectionFills(fixture, *reply), 0u);
}

namespace
{

// Two replies, one under the other, and a reply drawn inside a button.
constexpr char kTwoRepliesXml[] = R"(<uielement id="root">
  <MarkdownText id="first"/>
  <MarkdownText id="second"/>
  <Button id="button"><MarkdownText id="inner"/></Button>
</uielement>)";
constexpr char kTwoRepliesCss[] = R"(
#root { display: flex; flex-direction: column; width: 600px; height: 500px; selection-color: #ff0000; }
#first, #second, #inner { width: 560px; font-family: Roboto; font-size: 14px; color: #ffffff; }
#button { width: 580px; height: 40px; }
)";

MarkdownText* ReplyById(UITesting::IsolatedUIFixture& fixture, const char* id, const char* markdown)
{
    auto* reply = dynamic_cast<MarkdownText*>(fixture.Element(id));
    if (reply)
        reply->SetMarkdown(markdown);
    return reply;
}

} // namespace

// A path written as one inline code span copies as the path: the line may break it into pieces at
// its separators, but the copied text holds no space or break inside the span.
TEST(MarkdownTextTests, AnInlineCodePathCopiesWhole)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, "1. Open `Assets/Scenes/Gate.scene` in the editor.");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* open = LabelWithText(*reply, "Open ");
    Label* editor = LabelWithText(*reply, "editor.");
    ASSERT_NE(open, nullptr);
    ASSERT_NE(editor, nullptr);
    ASSERT_EQ(LabelWithText(*reply, "Assets/Scenes/Gate.scene"), nullptr) << "the span is drawn in pieces here";

    Drag(fixture, StartOf(*open), EndOf(*editor));
    EXPECT_EQ(CopyNow(fixture), "Open Assets/Scenes/Gate.scene in the editor.");
}

// An item and the items nested under it copy on their own lines, whatever kind each list is.
TEST(MarkdownTextTests, ANestedListOfTheOtherKindCopiesOnTheNextLine)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, "- a bullet\n  1. a nested step");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* word = LabelWithText(*reply, "bullet");
    ASSERT_NE(word, nullptr);
    Press(fixture, StartOf(*word));
    Release(fixture);
    Chord(fixture, Input::kKeyCode_A, Input::kModControl);
    EXPECT_EQ(CopyNow(fixture), "a bullet\n1. a nested step");
}


// Escape belongs to the selection only while there is one: with nothing selected it reaches the
// element around the text (a game's dialog closes on it).
TEST(MarkdownTextTests, EscapeWithNoSelectionReachesTheElementAroundTheText)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, kReply);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    int escapes = 0;
    fixture.Element("root")->RegisterEventHandler(kEventKeyDown, [&escapes](UIEvent& event) {
        if (event.Key == Input::kKeyCode_Escape)
            ++escapes;
    });
    Label* word = LabelWithText(*reply, "second");
    ASSERT_NE(word, nullptr);
    Press(fixture, StartOf(*word));
    Release(fixture);

    Chord(fixture, Input::kKeyCode_Escape, 0);
    const int reachedWithNoSelection = escapes;
    EXPECT_GT(reachedWithNoSelection, 0) << "with nothing selected, Escape bubbles on";
    Chord(fixture, Input::kKeyCode_A, Input::kModControl);
    Chord(fixture, Input::kKeyCode_Escape, 0);
    EXPECT_EQ(escapes, reachedWithNoSelection) << "with a selection, Escape collapses it and stops there";
}

// A new selection clears the selection of every other text in the window: one selection, as a
// document has one.
TEST(MarkdownTextTests, ANewSelectionClearsTheOtherSelections)
{
    UITesting::IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kTwoRepliesXml, kTwoRepliesCss))
        GTEST_SKIP() << fixture.Diagnostic();
    MarkdownText* first = ReplyById(fixture, "first", "Alpha beta gamma");
    MarkdownText* second = ReplyById(fixture, "second", "Delta epsilon zeta");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    fixture.Settle();
    Drag(fixture, StartOf(*LabelWithText(*first, "Alpha ")), EndOf(*LabelWithText(*first, "beta ")));
    ASSERT_GT(CountLabelsWithASelection(*first), 0u);

    Drag(fixture, StartOf(*LabelWithText(*second, "Delta ")), EndOf(*LabelWithText(*second, "epsilon ")));
    EXPECT_GT(CountLabelsWithASelection(*second), 0u);
    EXPECT_EQ(CountLabelsWithASelection(*first), 0u) << "the first selection stayed beside the new one";
    EXPECT_EQ(CopyNow(fixture), "Delta epsilon ");
}

// Text drawn inside a button leaves the press to the button: the button keeps its click and takes
// the focus as it does without the text, and nothing is selected.
TEST(MarkdownTextTests, APressOnTextInsideAButtonIsTheButtons)
{
    UITesting::IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kTwoRepliesXml, kTwoRepliesCss))
        GTEST_SKIP() << fixture.Diagnostic();
    MarkdownText* inner = ReplyById(fixture, "inner", "Press me");
    auto* button = dynamic_cast<Button*>(fixture.Element("button"));
    ASSERT_NE(inner, nullptr);
    ASSERT_NE(button, nullptr);
    int clicks = 0;
    button->SetOnClick([&clicks](UIEvent&) { ++clicks; });
    fixture.Settle();
    Label* word = LabelWithText(*inner, "Press ");
    ASSERT_NE(word, nullptr);

    Press(fixture, StartOf(*word));
    EXPECT_FALSE(inner->IsFocusTargetForId(fixture.Manager().GetFocusedElementId()))
        << "the press moved the focus into the text while the button held it";
    Release(fixture);
    EXPECT_EQ(clicks, 1) << "the button's click";
    EXPECT_TRUE(button->IsFocusTargetForId(fixture.Manager().GetFocusedElementId()))
        << "the focus is on " << fixture.Manager().GetFocusedElementId() << ", not on the button";
    EXPECT_EQ(CountLabelsWithASelection(*inner), 0u);
}

// A press on a control inside the text (a code block's Copy button) is the control's: the selection
// stays as it was.
TEST(MarkdownTextTests, APressOnTheCodeBlocksCopyButtonKeepsTheSelection)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, kReply);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* word = LabelWithText(*reply, "second");
    const UIElement* copy = FindByClass(*reply, "markdown-code-copy");
    ASSERT_NE(word, nullptr);
    ASSERT_NE(copy, nullptr);
    Press(fixture, StartOf(*word));
    Release(fixture);
    Chord(fixture, Input::kKeyCode_A, Input::kModControl);
    const size_t selected = CountLabelsWithASelection(*reply);
    ASSERT_GT(selected, 0u);

    Press(fixture, {copy->GetLayoutX() + copy->GetLayoutWidth() * 0.5f, copy->GetLayoutY() + copy->GetLayoutHeight() * 0.5f});
    Release(fixture);
    EXPECT_EQ(CountLabelsWithASelection(*reply), selected) << "the press on Copy changed the selection";
}

namespace
{

// The selection fill a label paints; a zero-size rect when it paints none.
UI::UIPrimitive SelectionFillOf(const UITesting::IsolatedUIFixture& fixture, const Label& label)
{
    for (const UI::UIPrimitive& primitive : PrimitivesOf(fixture, label))
        if (IsSelectionFill(primitive))
            return primitive;
    return UI::UIPrimitive{};
}

} // namespace


namespace
{

// The selection fills of the labels on one line, left to right.
std::vector<UI::UIPrimitive> LineFills(const UITesting::IsolatedUIFixture& fixture, const UIElement& root)
{
    std::vector<const Label*> labels;
    CollectLabels(root, labels);
    std::vector<UI::UIPrimitive> fills;
    for (const Label* label : labels)
    {
        const UI::UIPrimitive fill = SelectionFillOf(fixture, *label);
        if (fill.W > 0.0f)
            fills.push_back(fill);
    }
    std::sort(fills.begin(), fills.end(),
              [](const UI::UIPrimitive& a, const UI::UIPrimitive& b) { return a.X < b.X; });
    return fills;
}

// The first glyph a label draws (its first primitive that is not a fill).
UI::UIPrimitive FirstGlyphOf(const UITesting::IsolatedUIFixture& fixture, const Label& label)
{
    for (const UI::UIPrimitive& primitive : PrimitivesOf(fixture, label))
        if (UI::GetMode(primitive.ModeAndFlags) != UI::PrimitiveMode::Rect)
            return primitive;
    return UI::UIPrimitive{};
}

// The n-th glyph a label draws.
UI::UIPrimitive GlyphOf(const UITesting::IsolatedUIFixture& fixture, const Label& label, size_t index)
{
    size_t seen = 0;
    for (const UI::UIPrimitive& primitive : PrimitivesOf(fixture, label))
        if (UI::GetMode(primitive.ModeAndFlags) != UI::PrimitiveMode::Rect && seen++ == index)
            return primitive;
    return UI::UIPrimitive{};
}

// The cursor the manager reports (into `shown`, through its cursor callback) with the pointer
// 2 px inside `element`'s left edge.
CursorStyle CursorShownOver(UITesting::IsolatedUIFixture& fixture, const UIElement& element, const CursorStyle& shown)
{
    fixture.Manager().OnMouseMove(element.GetLayoutX() + 2.0f, element.GetLayoutY() + element.GetLayoutHeight() * 0.5f);
    fixture.StepFrame();
    fixture.StepFrame();
    return shown;
}

} // namespace

// Wherever a line of words lands between device pixels, the selection over it is one band: each
// word's fill meets the next one's, with no unfilled column between them.
TEST(MarkdownTextTests, ASelectedLineIsOneBandAtEveryFractionalOffset)
{
    constexpr int kSteps = 16;
    for (const float scale : {1.0f, 1.25f, 2.0f})
    {
        for (int step = 0; step < kSteps; ++step)
        {
            UITesting::IsolatedUIFixture fixture;
            const std::string offset =
                "#reply { margin-left: " + FormatFloat(static_cast<float>(step) / kSteps) + "px; }";
            MarkdownText* reply =
                BuildStyledReply(fixture, scale, "every lamp along the wall and the lantern", offset);
            if (!fixture.DeviceAvailable())
                GTEST_SKIP() << "Device init failed";
            ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
            Label* first = LabelWithText(*reply, "every ");
            Label* last = LabelWithText(*reply, "lantern");
            ASSERT_NE(first, nullptr);
            ASSERT_NE(last, nullptr);
            Drag(fixture, StartOf(*first), EndOf(*last));

            const std::vector<UI::UIPrimitive> fills = LineFills(fixture, *reply);
            ASSERT_EQ(fills.size(), 8u) << "scale " << scale << ", offset " << step << "/16";
            EXPECT_EQ(fills.front().X, std::round(fills.front().X)) << "an edge between device pixels";
            for (size_t index = 1; index < fills.size(); ++index)
                EXPECT_EQ(fills[index - 1].X + fills[index - 1].W, fills[index].X)
                    << "an unfilled column or an overlap before word " << index << "; scale " << scale
                    << ", offset " << step << "/16";
        }
    }
}

// Select All in one text clears the selection of every other text in the window, as a drag does.
TEST(MarkdownTextTests, SelectAllClearsTheOtherSelections)
{
    UITesting::IsolatedUIFixture fixture;
    if (!fixture.Build(1.0f, kTwoRepliesXml, kTwoRepliesCss))
        GTEST_SKIP() << fixture.Diagnostic();
    MarkdownText* first = ReplyById(fixture, "first", "Alpha beta gamma");
    MarkdownText* second = ReplyById(fixture, "second", "Delta epsilon zeta");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    fixture.Settle();
    Drag(fixture, StartOf(*LabelWithText(*first, "Alpha ")), EndOf(*LabelWithText(*first, "beta ")));
    ASSERT_GT(CountLabelsWithASelection(*first), 0u);

    Press(fixture, StartOf(*LabelWithText(*second, "Delta ")));
    Release(fixture);
    Chord(fixture, Input::kKeyCode_A, Input::kModControl);
    EXPECT_GT(CountLabelsWithASelection(*second), 0u);
    EXPECT_EQ(CountLabelsWithASelection(*first), 0u) << "Select All left the first selection beside the new one";
    EXPECT_EQ(CopyNow(fixture), "Delta epsilon zeta");
}

// The pointer shows the I-beam over the words and the code it can select, the hand over a link, and
// the arrow over the parts of a reply that are not text (a code block's language name).
TEST(MarkdownTextTests, ThePointerShowsTheTextCursorOnlyOverText)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply =
        BuildReply(fixture, 1.0f, "Read [the guide](https://example.com/guide) first.\n\n```glsl\nlet x = 1;\n```");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    CursorStyle shown = CursorStyle::Auto;
    fixture.Manager().SetCursorCallback([&shown](CursorStyle cursor) { shown = cursor; });
    const UIElement* word = LabelWithText(*reply, "Read ");
    const UIElement* link = FindByClass(*reply, "markdown-link");
    const UIElement* code = FindByClass(*reply, "markdown-code-text");
    const UIElement* language = FindByClass(*reply, "markdown-code-language");
    ASSERT_NE(word, nullptr);
    ASSERT_NE(link, nullptr);
    ASSERT_NE(code, nullptr);
    ASSERT_NE(language, nullptr);
    EXPECT_EQ(CursorShownOver(fixture, *word, shown), CursorStyle::Text);
    EXPECT_EQ(CursorShownOver(fixture, *link, shown), CursorStyle::Pointer);
    EXPECT_EQ(CursorShownOver(fixture, *code, shown), CursorStyle::Text);
    EXPECT_EQ(CursorShownOver(fixture, *language, shown), CursorStyle::Auto) << "the language name is not selectable text";
}

// A right-aligned block of two lines hit-tests each line where it is drawn: a drag over the short
// line's glyphs copies that line whole, at content scale 1.25.
TEST(MarkdownTextTests, ARightAlignedLineIsHitWhereItIsDrawn)
{
    constexpr float kScale = 1.25f;
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildStyledReply(fixture, kScale, "```\nshort\na much longer second line\n```",
                                           ".markdown-code-text { text-align: right; }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    auto* code = dynamic_cast<const Label*>(FindByClass(*reply, "markdown-code-text"));
    ASSERT_NE(code, nullptr);
    const UI::UIPrimitive glyph = FirstGlyphOf(fixture, *code);
    ASSERT_GT(glyph.W, 0.0f);
    const float lineY = (glyph.Y + glyph.H * 0.5f) / kScale;

    Drag(fixture, {glyph.X / kScale + 1.0f, lineY}, {code->GetLayoutX() + code->GetLayoutWidth() + 1.0f, lineY});
    EXPECT_EQ(CopyNow(fixture), "short");
}

// An ellipsized word is drawn from its left edge whatever its text-align says, and is hit there:
// a drag over its first three glyphs copies them.
TEST(MarkdownTextTests, AnEllipsizedWordIsHitWhereItIsDrawn)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildStyledReply(
        fixture, 1.0f, "abcdefghijklmno",
        ".markdown-word { width: 48px; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; text-align: right; }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* word = LabelWithText(*reply, "abcdefghijklmno");
    ASSERT_NE(word, nullptr);
    ASSERT_TRUE(word->WasLastRunEllipsized()) << "the word is not ellipsized in this sheet";
    const UI::UIPrimitive first = GlyphOf(fixture, *word, 0);
    const UI::UIPrimitive fourth = GlyphOf(fixture, *word, 3);
    ASSERT_GT(fourth.W, 0.0f);
    const float lineY = first.Y + first.H * 0.5f;

    Drag(fixture, {first.X + 0.5f, lineY}, {fourth.X + 0.5f, lineY});
    EXPECT_EQ(CopyNow(fixture), "abc");
}

// The band follows the words through a reflow: when a wider text brings every word of a selection
// onto one row, each word's fill runs on over the space to the next one.
TEST(MarkdownTextTests, TheBandFollowsTheWordsThroughAReflow)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildStyledReply(fixture, 1.0f, "every lamp along the wall",
                                           "#reply { width: 90px; } .markdown-word { margin-right: 6px; }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* first = LabelWithText(*reply, "every ");
    Label* last = LabelWithText(*reply, "wall");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(last, nullptr);
    ASSERT_GT(last->GetLayoutY(), first->GetLayoutY()) << "the narrow text does not wrap";
    Drag(fixture, StartOf(*first), EndOf(*last));

    reply->Style().Set(Style::Width, StyleLength::Px(560.0f));
    reply->MarkDirty(UIElement::LayoutDirty | UIElement::VisualDirty);
    fixture.Settle();
    ASSERT_EQ(last->GetLayoutY(), first->GetLayoutY()) << "the wide text still wraps";
    const std::vector<UI::UIPrimitive> fills = LineFills(fixture, *reply);
    ASSERT_EQ(fills.size(), 5u);
    for (size_t index = 1; index < fills.size(); ++index)
        EXPECT_EQ(fills[index - 1].X + fills[index - 1].W, fills[index].X) << "a gap before word " << index;
}

// A selection from a word, over a code chip, to the next word is one band: the fill runs over the
// label of the space after the chip, which draws nothing.
TEST(MarkdownTextTests, ASelectionAcrossAnInlineCodeChipIsOneBand)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, "Open `lamp` in the hall");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* first = LabelWithText(*reply, "Open ");
    Label* last = LabelWithText(*reply, "hall");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(last, nullptr);
    ASSERT_NE(LabelWithText(*reply, "lamp"), nullptr) << "the code is not a label of its own";
    Drag(fixture, StartOf(*first), EndOf(*last));

    const std::vector<UI::UIPrimitive> fills = LineFills(fixture, *reply);
    ASSERT_GE(fills.size(), 4u);
    for (size_t index = 1; index < fills.size(); ++index)
        EXPECT_EQ(fills[index - 1].X + fills[index - 1].W, fills[index].X) << "a gap before label " << index;
}

// A chip inside a selection is filled from its left border to its right border, on both sides
// alike, at every content scale.
TEST(MarkdownTextTests, AChipInsideASelectionIsFilledBorderToBorder)
{
    for (const float scale : {1.0f, 1.25f, 2.0f})
    {
        UITesting::IsolatedUIFixture fixture;
        MarkdownText* reply = BuildReply(fixture, scale, "Open `lamp` in the hall");
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "Device init failed";
        ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
        Label* chip = LabelWithText(*reply, "lamp");
        ASSERT_NE(chip, nullptr);
        Drag(fixture, StartOf(*LabelWithText(*reply, "Open ")), EndOf(*LabelWithText(*reply, "hall")));

        const UI::UIPrimitive fill = SelectionFillOf(fixture, *chip);
        ASSERT_GT(fill.W, 0.0f) << "scale " << scale;
        EXPECT_EQ(fill.X, std::round(chip->GetLayoutX() * scale)) << "the chip's left side is not filled; scale " << scale;
        EXPECT_GE(fill.X + fill.W, std::round((chip->GetLayoutX() + chip->GetLayoutWidth()) * scale))
            << "the chip's right side is not filled; scale " << scale;
    }
}

// A selection stays one band while its reply grows: the rebuilt words still fill to the next word.
TEST(MarkdownTextTests, TheBandStaysWholeWhileTheReplyGrows)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildStyledReply(fixture, 1.0f, "every lamp along the wall and the lantern",
                                           "#reply { margin-left: " + FormatFloat(1.0f / 16.0f) + "px; }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Drag(fixture, StartOf(*LabelWithText(*reply, "every ")), EndOf(*LabelWithText(*reply, "lantern")));

    reply->SetMarkdown("every lamp along the wall and the lantern glows");
    fixture.Settle();
    const std::vector<UI::UIPrimitive> fills = LineFills(fixture, *reply);
    ASSERT_EQ(fills.size(), 8u);
    for (size_t index = 1; index < fills.size(); ++index)
        EXPECT_EQ(fills[index - 1].X + fills[index - 1].W, fills[index].X) << "a gap before word " << index;
}

// A selection from a line of one word into the line below fills that word whole: the fill runs on
// only to text on its own row.
TEST(MarkdownTextTests, AOneWordLineKeepsItsFillWhenTheSelectionGoesOnBelow)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, "Lamps\n\nKeep the light warm");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* title = LabelWithText(*reply, "Lamps");
    Label* last = LabelWithText(*reply, "warm");
    ASSERT_NE(title, nullptr);
    ASSERT_NE(last, nullptr);
    ASSERT_GT(last->GetLayoutY(), title->GetLayoutY()) << "the second paragraph is not below the first";
    Drag(fixture, StartOf(*title), EndOf(*last));

    const UI::UIPrimitive fill = SelectionFillOf(fixture, *title);
    const UI::UIPrimitive glyph = GlyphOf(fixture, *title, 4);
    ASSERT_GT(glyph.W, 0.0f);
    EXPECT_GE(fill.X + fill.W, glyph.X + glyph.W - 1.0f) << "the fill stops before the word's last glyph";
}

// A chip that starts or ends a row inside a selection is filled from its left border to its right
// border, and two chips in a row are one band, at every content scale.
TEST(MarkdownTextTests, AChipAtTheEdgeOfARowIsFilledBorderToBorder)
{
    for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f})
    {
        UITesting::IsolatedUIFixture fixture;
        MarkdownText* reply = BuildReply(fixture, scale, "Keep `oil` `wax` near\n\n- `lamp` lit by the `wick`\n- and the hall");
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "Device init failed";
        ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
        Label* oil = LabelWithText(*reply, "oil");
        Label* wax = LabelWithText(*reply, "wax");
        Label* lamp = LabelWithText(*reply, "lamp");
        Label* wick = LabelWithText(*reply, "wick");
        ASSERT_TRUE(oil && wax && lamp && wick);
        Drag(fixture, StartOf(*LabelWithText(*reply, "Keep ")), EndOf(*LabelWithText(*reply, "hall")));

        const UI::UIPrimitive oilFill = SelectionFillOf(fixture, *oil);
        const UI::UIPrimitive waxFill = SelectionFillOf(fixture, *wax);
        const UI::UIPrimitive lampFill = SelectionFillOf(fixture, *lamp);
        const UI::UIPrimitive wickFill = SelectionFillOf(fixture, *wick);
        EXPECT_EQ(oilFill.X + oilFill.W, waxFill.X) << "a gap between two chips; scale " << scale;
        EXPECT_EQ(waxFill.X, std::round(wax->GetLayoutX() * scale)) << "scale " << scale;
        EXPECT_EQ(lampFill.X, std::round(lamp->GetLayoutX() * scale)) << "a chip that starts a row; scale " << scale;
        EXPECT_GE(wickFill.X + wickFill.W, std::round((wick->GetLayoutX() + wick->GetLayoutWidth()) * scale))
            << "a chip that ends a row; scale " << scale;
    }
}

// A code block of one line inside a selection keeps its line's span: the band does not run on
// over the empty width of the block.
TEST(MarkdownTextTests, AOneLineCodeBlockInsideASelectionKeepsItsLineSpan)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, "Run this\n\n```\nlet x = 1;\n```\n\nThen go");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* code = LabelWithText(*reply, "let x = 1;");
    ASSERT_NE(code, nullptr);
    Drag(fixture, StartOf(*LabelWithText(*reply, "Run ")), EndOf(*LabelWithText(*reply, "go")));

    float glyphRight = 0.0f;
    for (const UI::UIPrimitive& primitive : PrimitivesOf(fixture, *code))
        if (UI::GetMode(primitive.ModeAndFlags) != UI::PrimitiveMode::Rect)
            glyphRight = std::max(glyphRight, primitive.X + primitive.W);
    const UI::UIPrimitive fill = SelectionFillOf(fixture, *code);
    ASSERT_GT(fill.W, 0.0f);
    EXPECT_LE(fill.X + fill.W, glyphRight + 8.0f) << "the band runs over the empty width of the code block";
}

// A chip inside a selection is filled from its top border to its bottom border at a fractional
// content scale, wherever its row lands between device pixels: no row of its ground shows.
TEST(MarkdownTextTests, AChipInsideASelectionIsFilledTopToBottom)
{
    constexpr int kSteps = 4;
    for (const float scale : {1.25f, 1.5f})
    {
        for (int step = 0; step < kSteps; ++step)
        {
            UITesting::IsolatedUIFixture fixture;
            const std::string offset =
                "#reply { margin-top: " + FormatFloat(static_cast<float>(step) / kSteps) + "px; }";
            MarkdownText* reply = BuildStyledReply(fixture, scale, "Open `lamp` in the hall", offset);
            if (!fixture.DeviceAvailable())
                GTEST_SKIP() << "Device init failed";
            ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
            Label* chip = LabelWithText(*reply, "lamp");
            ASSERT_NE(chip, nullptr);
            Drag(fixture, StartOf(*LabelWithText(*reply, "Open ")), EndOf(*LabelWithText(*reply, "hall")));

            // The chip paints its box on whole device pixels (SnapPaintRect) and its border one
            // device pixel thick at these scales; its ground lies between.
            const float groundTop = std::round(chip->GetLayoutY() * scale) + 1.0f;
            const float groundBottom = std::round((chip->GetLayoutY() + chip->GetLayoutHeight()) * scale) - 1.0f;
            const UI::UIPrimitive fill = SelectionFillOf(fixture, *chip);
            ASSERT_GT(fill.H, 0.0f) << "scale " << scale << ", offset " << step << "/4";
            EXPECT_LE(fill.Y, groundTop) << "a row of the chip's ground above the band; scale " << scale
                                         << ", offset " << step << "/4";
            EXPECT_GE(fill.Y + fill.H, groundBottom) << "a row of the chip's ground below the band; scale " << scale
                                                     << ", offset " << step << "/4";
        }
    }
}

// The rows of one block inside a selection are one band from top to bottom: the bands of two
// rows meet, in a paragraph and in a list item alike, with chips on the rows.
TEST(MarkdownTextTests, TheWrappedRowsOfABlockMeet)
{
    for (const float scale : {1.0f, 1.25f, 2.0f})
    {
        for (const char* markdown : {"Open the `Gate` door and light the `lamp` in the hall by the wall",
                                     "1. Open the `Gate` door and light the `lamp` in the hall by the wall"})
        {
            UITesting::IsolatedUIFixture fixture;
            MarkdownText* reply = BuildStyledReply(fixture, scale, markdown, "#reply { width: 200px; }");
            if (!fixture.DeviceAvailable())
                GTEST_SKIP() << "Device init failed";
            ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
            Label* first = LabelWithText(*reply, "Open ");
            Label* last = LabelWithText(*reply, "wall");
            ASSERT_TRUE(first && last);
            ASSERT_GT(last->GetLayoutY(), first->GetLayoutY()) << "the text does not wrap";
            Drag(fixture, StartOf(*first), EndOf(*last));

            std::vector<UI::UIPrimitive> fills = LineFills(fixture, *reply);
            // The fills on one row share its top and its bottom.
            for (const UI::UIPrimitive& a : fills)
                for (const UI::UIPrimitive& b : fills)
                    if (a.Y < b.Y + b.H && b.Y < a.Y + a.H)
                    {
                        EXPECT_TRUE(a.Y == b.Y && a.H == b.H) << "two fills of one row: y " << a.Y << " h " << a.H
                                                              << " and y " << b.Y << " h " << b.H << "; scale " << scale;
                    }
            std::sort(fills.begin(), fills.end(),
                      [](const UI::UIPrimitive& a, const UI::UIPrimitive& b) { return a.Y < b.Y; });
            // Rows top to bottom: a fill that starts at or below a row's lowest bottom starts the next.
            float rowBottom = fills.front().Y + fills.front().H;
            size_t rows = 1;
            for (const UI::UIPrimitive& fill : fills)
            {
                if (fill.Y >= rowBottom)
                {
                    EXPECT_EQ(fill.Y, rowBottom) << "a stripe of " << fill.Y - rowBottom << " px above row " << rows
                                                 << "; scale " << scale << ", " << markdown;
                    ++rows;
                }
                rowBottom = std::max(rowBottom, fill.Y + fill.H);
            }
            EXPECT_GE(rows, 2u) << "scale " << scale << ", " << markdown;
        }
    }
}

// Inside a selection no two fills overlap, so no pixel of the band is blended twice, also where
// a link's underline or a chip runs past its row.
TEST(MarkdownTextTests, NoTwoFillsOfASelectionOverlap)
{
    for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f})
    {
        for (const char* markdown : {"Open the [Gate door](https://example.com/gate) and light the lamp in the hall by the wall",
                                     "1. Open the `Gate` door and light the `lamp` in the hall by the wall"})
        {
            UITesting::IsolatedUIFixture fixture;
            MarkdownText* reply = BuildStyledReply(fixture, scale, markdown, "#reply { width: 200px; }");
            if (!fixture.DeviceAvailable())
                GTEST_SKIP() << "Device init failed";
            ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
            Drag(fixture, StartOf(*LabelWithText(*reply, "Open ")), EndOf(*LabelWithText(*reply, "wall")));
            const std::vector<UI::UIPrimitive> fills = LineFills(fixture, *reply);
            for (size_t first = 0; first < fills.size(); ++first)
                for (size_t second = first + 1; second < fills.size(); ++second)
                {
                    const UI::UIPrimitive& a = fills[first];
                    const UI::UIPrimitive& b = fills[second];
                    EXPECT_FALSE(a.X < b.X + b.W && b.X < a.X + a.W && a.Y < b.Y + b.H && b.Y < a.Y + a.H)
                        << "two fills overlap at y " << std::max(a.Y, b.Y) << "; scale " << scale << ", " << markdown;
                }
        }
    }
}

// Two rows of one paragraph, and two words of one row, meet on one device pixel edge wherever the
// text lands on the layout grid (1/64 device px): no stripe between them and no pixel filled twice.
TEST(MarkdownTextTests, TheFillsOfAParagraphMeetAtEveryGridOffset)
{
    constexpr int kGridSteps = 64;
    for (const float scale : {1.25f, 1.5f})
    {
        for (const char* markdown :
             {"Open the [Gate door](https://example.com/gate) and light the lamp in the hall by the wall",
              "Open the [Gate door](https://example.com/gate) and the `lamp` and the [wick](https://example.com/w) and the `oil` by the wall"})
        {
            for (int step = 0; step < kGridSteps; ++step)
            {
                UITesting::IsolatedUIFixture fixture;
                const std::string phase = FormatFloat(static_cast<float>(step) / (kGridSteps * scale));
                const std::string offset =
                    "#reply { width: 200px; margin-top: " + phase + "px; margin-left: " + phase + "px; }";
                MarkdownText* reply = BuildStyledReply(fixture, scale, markdown, offset);
                if (!fixture.DeviceAvailable())
                    GTEST_SKIP() << "Device init failed";
                ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
                Drag(fixture, StartOf(*LabelWithText(*reply, "Open ")), EndOf(*LabelWithText(*reply, "wall")));
                const std::vector<UI::UIPrimitive> fills = LineFills(fixture, *reply);
                for (const UI::UIPrimitive& lower : fills)
                {
                    float above = std::numeric_limits<float>::lowest();
                    for (const UI::UIPrimitive& upper : fills)
                        if (upper.Y < lower.Y && upper.X < lower.X + lower.W && lower.X < upper.X + upper.W)
                            above = std::max(above, upper.Y + upper.H);
                    if (above > lower.Y - 3.0f)
                    {
                        EXPECT_EQ(lower.Y, above) << "scale " << scale << ", offset " << step << "/64 device px";
                    }
                }
                for (const UI::UIPrimitive& before : fills)
                    for (const UI::UIPrimitive& after : fills)
                        if (after.Y == before.Y && after.X > before.X && after.X < before.X + before.W + 3.0f)
                        {
                            EXPECT_EQ(after.X, before.X + before.W)
                                << "scale " << scale << ", offset " << step << "/64 device px";
                        }
            }
        }
    }
}

// In a host that wraps, two code blocks keep the gap between them: the band of the first ends at
// its text's box.
TEST(MarkdownTextTests, TwoCodeBlocksInAWrappingHostKeepTheGapBetweenThem)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildStyledReply(fixture, 1.0f, "Run this\n\n```\nlet x = 1;\n```\n\n```\nlet y = 2;\n```\n\nAnd stop",
                                           "#root { flex-direction: row; flex-wrap: wrap; }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Label* code = LabelWithText(*reply, "let x = 1;");
    ASSERT_NE(code, nullptr);
    Drag(fixture, StartOf(*LabelWithText(*reply, "Run ")), EndOf(*LabelWithText(*reply, "stop")));
    const UI::UIPrimitive fill = SelectionFillOf(fixture, *code);
    ASSERT_GT(fill.H, 0.0f);
    EXPECT_LE(fill.Y + fill.H, code->GetLayoutY() + code->GetLayoutHeight() + 1.0f)
        << "the band of the first block runs down to the second";
}

// A drag that goes on below the text selects to its end, wherever the pointer's x is.
TEST(MarkdownTextTests, ADragBelowTheTextSelectsToItsEnd)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildReply(fixture, 1.0f, "Alpha beta gamma delta\n\nOne two three four five six seven");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Press(fixture, StartOf(*LabelWithText(*reply, "Alpha ")));
    const WindowPoint into = EndOf(*LabelWithText(*reply, "beta "));
    fixture.Manager().OnMouseMove(into.X, into.Y);
    fixture.StepFrame();
    fixture.Manager().OnMouseMove(reply->GetLayoutX() + 2.0f, reply->GetLayoutY() + reply->GetLayoutHeight() + 40.0f);
    fixture.StepFrame();
    Release(fixture);
    EXPECT_EQ(CopyNow(fixture), "Alpha beta gamma delta\n\nOne two three four five six seven");
}

// A drag that goes on above the text selects to its start, wherever the pointer's x is.
TEST(MarkdownTextTests, ADragAboveTheTextSelectsToItsStart)
{
    UITesting::IsolatedUIFixture fixture;
    MarkdownText* reply = BuildStyledReply(fixture, 1.0f, "Alpha beta gamma delta\n\nOne two three four five six seven",
                                           "#reply { margin-top: 60px; }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "Device init failed";
    ASSERT_NE(reply, nullptr) << fixture.Diagnostic();
    Press(fixture, EndOf(*LabelWithText(*reply, "seven")));
    const WindowPoint into = StartOf(*LabelWithText(*reply, "six "));
    fixture.Manager().OnMouseMove(into.X, into.Y);
    fixture.StepFrame();
    fixture.Manager().OnMouseMove(reply->GetLayoutX() + reply->GetLayoutWidth() - 2.0f, reply->GetLayoutY() - 40.0f);
    fixture.StepFrame();
    Release(fixture);
    EXPECT_EQ(CopyNow(fixture), "Alpha beta gamma delta\n\nOne two three four five six seven");
}

namespace
{

struct FlowRowBounds
{
    float Top = 0.0f;
    float Bottom = 0.0f;
};

// The wrapped rows of `flow` from top to bottom: each direct child's border box joins the last row
// whose vertical span overlaps it, or opens the next row.
std::vector<FlowRowBounds> CollectFlowRows(const UIElement& flow)
{
    std::vector<FlowRowBounds> rows;
    for (const auto& child : flow.GetChildren())
    {
        if (!child)
            continue;
        const float top = child->GetLayoutY();
        const float bottom = top + child->GetLayoutHeight();
        if (rows.empty() || top >= rows.back().Bottom)
            rows.push_back({top, bottom});
        else
        {
            rows.back().Top = std::min(rows.back().Top, top);
            rows.back().Bottom = std::max(rows.back().Bottom, bottom);
        }
    }
    return rows;
}

} // namespace

// A row holding an inline-code chip takes the same height in a paragraph as in a list item: each
// row ends where its lowest item ends, and the next row starts there with no stray pixel gap.
TEST(MarkdownTextTests, ParagraphRowWithInlineCodeChipMatchesListItemRowHeight)
{
    constexpr const char* kText = "Open the `Gate` door and light the `lamp` in the hall by the wall";
    const std::string listMarkdown = std::string("1. ") + kText;
    constexpr float kFlowWidthPx = 200.0f;
    constexpr float kExactPx = 0.01f;

    // Test both the default sheet's monospace stack and a chip whose staged Roboto metrics have a
    // smaller ascent than the body text (19 px border box shifted 1 px down inside its word group),
    // so the baseline-group measure path runs identically on every platform.
    struct ChipCase
    {
        const char* Name;
        const char* ExtraCss;
    };
    constexpr ChipCase kCases[] = {
        {"default-mono", ""},
        {"shorter-ascent-chip", ".markdown-code { font-family: Roboto; font-size: 12px; padding-bottom: 1px; }"},
    };

    for (const ChipCase& chipCase : kCases)
    {
        const std::string paragraphCss =
            "#reply { width: " + FormatFloat(kFlowWidthPx) + "px; } " + chipCase.ExtraCss;

        UITesting::IsolatedUIFixture paragraphFixture;
        MarkdownText* paragraphReply = BuildStyledReply(paragraphFixture, 1.0f, kText, paragraphCss);
        if (!paragraphFixture.DeviceAvailable())
            GTEST_SKIP() << "Device init failed";
        ASSERT_NE(paragraphReply, nullptr) << chipCase.Name << ": " << paragraphFixture.Diagnostic();
        const UIElement* paragraphFlow = FindByClass(*paragraphReply, "markdown-paragraph");
        ASSERT_NE(paragraphFlow, nullptr) << chipCase.Name;

        UITesting::IsolatedUIFixture listFixture;
        MarkdownText* listReply = BuildStyledReply(listFixture, 1.0f, listMarkdown.c_str(), paragraphCss);
        ASSERT_NE(listReply, nullptr) << chipCase.Name << ": " << listFixture.Diagnostic();
        const UIElement* listFlow = FindByClass(*listReply, "markdown-list-text");
        const UIElement* marker = FindByClass(*listReply, "markdown-list-marker");
        ASSERT_NE(listFlow, nullptr) << chipCase.Name;
        ASSERT_NE(marker, nullptr) << chipCase.Name;

        // Widen a second list item by its marker so both flows lay out the exact same children at
        // the exact same width.
        UITesting::IsolatedUIFixture sameWidthListFixture;
        const std::string widenedCss =
            "#reply { width: " + FormatFloat(kFlowWidthPx + marker->GetLayoutWidth()) + "px; } " +
            chipCase.ExtraCss;
        MarkdownText* sameWidthListReply =
            BuildStyledReply(sameWidthListFixture, 1.0f, listMarkdown.c_str(), widenedCss);
        ASSERT_NE(sameWidthListReply, nullptr) << chipCase.Name << ": " << sameWidthListFixture.Diagnostic();
        const UIElement* sameWidthListFlow = FindByClass(*sameWidthListReply, "markdown-list-text");
        ASSERT_NE(sameWidthListFlow, nullptr) << chipCase.Name;

        const std::vector<FlowRowBounds> paragraphRows = CollectFlowRows(*paragraphFlow);
        const std::vector<FlowRowBounds> listRows = CollectFlowRows(*listFlow);
        const std::vector<FlowRowBounds> sameWidthListRows = CollectFlowRows(*sameWidthListFlow);

        ASSERT_GE(paragraphRows.size(), 2u) << chipCase.Name;
        ASSERT_GE(listRows.size(), 2u) << chipCase.Name;
        ASSERT_EQ(paragraphRows.size(), sameWidthListRows.size()) << chipCase.Name;

        for (size_t rowIndex = 1; rowIndex < paragraphRows.size(); ++rowIndex)
        {
            EXPECT_NEAR(paragraphRows[rowIndex].Top, paragraphRows[rowIndex - 1].Bottom, kExactPx)
                << chipCase.Name << " paragraph row " << rowIndex << " starts at " << paragraphRows[rowIndex].Top
                << " after row " << (rowIndex - 1) << " ended at " << paragraphRows[rowIndex - 1].Bottom;
        }
        EXPECT_NEAR(paragraphFlow->GetLayoutY() + paragraphFlow->GetLayoutHeight(), paragraphRows.back().Bottom,
                    kExactPx)
            << chipCase.Name << " paragraph flow height " << paragraphFlow->GetLayoutHeight()
            << " exceeds last row bottom " << paragraphRows.back().Bottom;

        const float paragraphRow0Step = paragraphRows[1].Top - paragraphRows[0].Top;
        const float listRow0Step = listRows[1].Top - listRows[0].Top;
        EXPECT_NEAR(paragraphRow0Step, listRow0Step, kExactPx)
            << chipCase.Name << " paragraph row 0 step " << paragraphRow0Step << " vs list row 0 step "
            << listRow0Step;

        EXPECT_NEAR(paragraphFlow->GetLayoutHeight(), sameWidthListFlow->GetLayoutHeight(), kExactPx)
            << chipCase.Name << " paragraph height " << paragraphFlow->GetLayoutHeight()
            << " vs same-width list text height " << sameWidthListFlow->GetLayoutHeight();
        for (size_t rowIndex = 0; rowIndex < paragraphRows.size(); ++rowIndex)
        {
            const float paragraphOffset = paragraphRows[rowIndex].Top - paragraphFlow->GetLayoutY();
            const float listOffset = sameWidthListRows[rowIndex].Top - sameWidthListFlow->GetLayoutY();
            EXPECT_NEAR(paragraphOffset, listOffset, kExactPx)
                << chipCase.Name << " row " << rowIndex << " offset: paragraph " << paragraphOffset << " vs list "
                << listOffset;
        }
    }
}
