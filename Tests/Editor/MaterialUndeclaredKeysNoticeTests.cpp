// The material inspector's two notices: the line that names the values the shader does not use,
// with Remove Unused Values and Copy Shader Lines, and the unknown keys, with the nearest declared
// name. Leaf TU over the notices it builds; the layout cases use the real editor stylesheets.

#include <gtest/gtest.h>

#include "FixedScalePlatform.h"
#include "InspectorLayoutFixture.h"
#include "Inspectors/MaterialKeyNotices/UndeclaredKeysNotice.h"
#include "Inspectors/MaterialKeyNotices/UnusedValuesNotice.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialValidation.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

// The notice's own sheets, the shared button and visibility rules and the UI module's defaults (the
// Markdown look), in the order the editor attaches them after the theme.
const std::vector<std::string> kNoticeSheets{"Assets/UI/theme/core.css",
                                             GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Button.css",
                                             "Assets/UI/controls/InspectorNotice/InspectorNotice.css",
                                             "Assets/UI/controls/UnusedValuesNotice/UnusedValuesNotice.css",
                                             GE_UI_MODULE_SOURCE_DIR "/Assets/defaults.css"};

// A notice in a 383 px Inspector (the default) is 313 px wide: the material inspector's content column.
constexpr uint32_t kNoticeWidthInDefaultInspector = 313;
// A notice in a 270 px Inspector is 200 px wide.
constexpr uint32_t kNoticeWidthInNarrowInspector = 200;
// A notice in a 134 px Inspector (the default Inspector at scale 2, made narrower) is 64 px wide.
constexpr uint32_t kNoticeWidthInNarrowestInspector = 64;
// Layout rounds to a fraction of a pixel; containment is checked to this tolerance.
constexpr float kLayoutTolerance = 0.5f;
// The plate's bottom padding (InspectorNotice.css) and rounding, below its lowest part.
constexpr float kPlateBottomSpace = 8.0f;
// Frames after the build for the line's fit to reach the layout, one name per frame at most.
constexpr int kFitFrames = 12;
constexpr const char* kLineClass = "inspector-notice-markdown";

// The forward adapter's reads (laneless without a surface declaration) plus a
// surface-declared property (tint, packed to a lane).
Rendering::ShaderPropertyTable DeclaredTable()
{
    return Rendering::BuildShaderPropertyTable(
        {{"// @property float alphaCutoff default=0.5 range=0,1\n"
          "// @property float specularIor default=1.5 hidden\n"
          "// @property color transmissionColor default=1,1,1 hidden\n"
          "// @property float transmissionWeight default=0 hidden\n",
          "adapter_forward.glsl", Rendering::ShaderPropertyOrigin::Adapter},
         {"// @property color tint default=1,1,1\n", "surface.glsl",
          Rendering::ShaderPropertyOrigin::Surface}});
}

// Three values a transmission material sets and the declared surface does not use.
const MaterialPropertyMap kThreeUnusedValues{{"transmissionWeight", 1.0f},
                                             {"transmissionColor", std::vector<float>{0.2f, 0.6f, 0.9f}},
                                             {"specularIor", 1.33f}};

std::string Joined(const std::vector<std::string>& lines)
{
    std::string out;
    for (const std::string& line : lines)
        out += line + "\n";
    return out;
}

void Send(UIElement& element, EventId eventId)
{
    UIEvent e{};
    e.Id = eventId;
    e.Target = &element;
    e.CurrentTarget = &element;
    element.DispatchEvent(e);
}

float Right(const UIElement& element)
{
    return element.GetLayoutX() + element.GetLayoutWidth();
}

float Bottom(const UIElement& element)
{
    return element.GetLayoutY() + element.GetLayoutHeight();
}

bool Contains(const UIElement& outer, const UIElement& inner)
{
    return inner.GetLayoutX() >= outer.GetLayoutX() - kLayoutTolerance &&
           inner.GetLayoutY() >= outer.GetLayoutY() - kLayoutTolerance &&
           Right(inner) <= Right(outer) + kLayoutTolerance && Bottom(inner) <= Bottom(outer) + kLayoutTolerance;
}

// The label a button draws its text with.
Label* LabelOf(Button& button)
{
    for (const auto& child : button.GetChildren())
        if (auto* label = dynamic_cast<Label*>(child.get()))
            return label;
    return nullptr;
}

// Every label under `element`, depth first.
void CollectLabels(UIElement& element, std::vector<Label*>& labels)
{
    if (auto* label = dynamic_cast<Label*>(&element))
        labels.push_back(label);
    for (const auto& child : element.GetChildren())
        CollectLabels(*child, labels);
}

// The text the line shows: its words in order, as MarkdownText lays one label per word.
std::string LineText(UIElement& line)
{
    std::vector<Label*> labels;
    CollectLabels(line, labels);
    std::string text;
    for (const Label* label : labels)
        text += label->GetText();
    return text;
}

// The labels of the line that carry `className`, as their text.
std::vector<std::string> WordsWithClass(UIElement& line, const std::string& className)
{
    std::vector<Label*> labels;
    CollectLabels(line, labels);
    std::vector<std::string> words;
    for (const Label* label : labels)
        if (label->HasClass(className))
            words.push_back(label->GetText());
    return words;
}

// The rows the line's words take after layout.
// Measured apart from the control's own count: the line's height over the height of one plain word.
int Rows(UIElement& line)
{
    std::vector<Label*> labels;
    CollectLabels(line, labels);
    const auto plain = std::find_if(labels.begin(), labels.end(), [](const Label* label) {
        return !label->HasClass("markdown-code") && label->GetLayoutHeight() > 0.0f;
    });
    if (plain == labels.end())
        return 0;
    return static_cast<int>(std::lround(line.GetLayoutHeight() / (*plain)->GetLayoutHeight()));
}

// Lays the tree out again so that each name the line drops after a layout is laid out too.
void Settle(InspectorLayoutFixture& fixture)
{
    for (int frame = 0; frame < kFitFrames; ++frame)
        fixture.Ui->Update(1.0f / 60.0f, /*interactive=*/true);
}

// A line built from `content` without the inspector, for names the forward adapter does not read.
std::unique_ptr<UIElement> RootWithLine(Editor::UnusedValuesNotice::Content content)
{
    auto root = std::make_unique<UIElement>();
    root->AddChild(std::make_unique<Editor::UnusedValuesNotice>(std::move(content), []() {}));
    return root;
}

} // namespace

// The line for one value: the singular, the name in the code font, the buttons' tooltips naming the
// material file and what Copy copies, and no title.
TEST(MaterialUndeclaredKeysNotice, TheLineNamesOneValueInTheSingular)
{
    const auto table = DeclaredTable();
    const MaterialPropertyMap properties{{"specularIor", 1.33f}};
    const auto ignored =
        Rendering::FindIgnoredMaterialKeys(table.Properties, properties, Rendering::MaterialKeyword::None);
    ASSERT_EQ(ignored.size(), 1u);

    UIElement content;
    Editor::AddIgnoredKeysNotice(&content, ignored, properties, "water.glsl", "Glass.material", []() {});
    ASSERT_EQ(content.GetChildren().size(), 1u);
    UIElement* notice = content.GetChildren().front().get();
    UIElement* line = FindByClass(notice, kLineClass);
    auto* remove = dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-action"));
    auto* copy = dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-second-action"));
    UIElement* heading = FindByClass(notice, "inspector-notice-heading");
    ASSERT_NE(line, nullptr) << "the notice's layout did not load; InspectorNotice.uxml is staged beside the test";
    ASSERT_NE(remove, nullptr);
    ASSERT_NE(copy, nullptr);
    ASSERT_NE(heading, nullptr);

    EXPECT_FALSE(line->HasClass("hidden"));
    EXPECT_EQ(LineText(*line), "1 value in this material is not used by its shader: specularIor.");
    EXPECT_EQ(WordsWithClass(*line, "markdown-code"), (std::vector<std::string>{"specularIor"}))
        << "the name is not in the code font";
    EXPECT_EQ(line->GetTooltip(), "The shader uses 1.5 for \"specularIor\"; the material says 1.33.\n"
                                  "Declare it in water.glsl to use the material's value.");
    EXPECT_EQ(remove->GetTooltip(), "Remove this value from Glass.material. Undo restores it.");
    EXPECT_EQ(copy->GetTooltip(),
              "Copy the // @property line that declares this value. Paste it into water.glsl.");
    EXPECT_TRUE(heading->HasClass("hidden")) << "the line has a title";
}

// The line for three values names each in the code font, in the shader's order. Its tooltip gives
// each value the shader uses in place of the file's, and the file to declare them in; it opens above
// the line, off the buttons. Remove reaches the inspector's removal.
TEST(MaterialUndeclaredKeysNotice, TheLineNamesEachValueWithRemoveAndCopy)
{
    const auto table = DeclaredTable();
    const auto ignored = Rendering::FindIgnoredMaterialKeys(table.Properties, kThreeUnusedValues,
                                                            Rendering::MaterialKeyword::Transmission);
    ASSERT_EQ(ignored.size(), 3u);

    int removed = 0;
    UIElement content;
    Editor::AddIgnoredKeysNotice(&content, ignored, kThreeUnusedValues, "water.glsl", "Glass.material",
                                 [&removed]() { ++removed; });
    ASSERT_EQ(content.GetChildren().size(), 1u);
    UIElement* notice = content.GetChildren().front().get();
    UIElement* line = FindByClass(notice, kLineClass);
    auto* remove = dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-action"));
    auto* copy = dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-second-action"));
    ASSERT_NE(line, nullptr) << "the notice's layout did not load; InspectorNotice.uxml is staged beside the test";
    ASSERT_NE(remove, nullptr);
    ASSERT_NE(copy, nullptr);

    EXPECT_TRUE(notice->HasClass("material-notice")) << "the notice lost the inspector's row gap (inspector.css)";
    EXPECT_EQ(LineText(*line), "3 values in this material are not used by its shader: specularIor, "
                               "transmissionColor, transmissionWeight.");
    EXPECT_EQ(WordsWithClass(*line, "markdown-code").size(), 3u) << "a name is not in the code font";
    EXPECT_EQ(line->GetTooltip(),
              "The shader uses 1.5 for \"specularIor\"; the material says 1.33.\n"
              "The shader uses 1, 1, 1 for \"transmissionColor\"; the material says 0.2, 0.6, 0.9.\n"
              "The shader uses 0 for \"transmissionWeight\"; the material says 1.\n"
              "Declare them in water.glsl to use the material's values.");
    for (UIElement* part : {line, static_cast<UIElement*>(remove), static_cast<UIElement*>(copy)})
        EXPECT_EQ(part->GetTooltipPlacement(), UIElement::TooltipPlacement::Above)
            << "a tooltip of the notice opens where it can cover the other button";
    EXPECT_EQ(remove->GetText(), "Remove Unused Values");
    EXPECT_EQ(remove->GetTooltip(), "Remove these values from Glass.material. Undo restores them.");
    EXPECT_EQ(copy->GetText(), "Copy Shader Lines");
    EXPECT_EQ(copy->GetTooltip(),
              "Copy the // @property lines that declare these values. Paste them into water.glsl.");

    Send(*remove, kEventButtonClick);
    EXPECT_EQ(removed, 1) << "Remove Unused Values has to reach the inspector's removal";
}

// The line names only the values the material file holds, in the file's order: a value the load
// fills in (transmissionWeight, when transmission is on) is no value the author can remove.
TEST(MaterialUndeclaredKeysNotice, TheLineNamesTheFilesKeysInTheFilesOrder)
{
    const auto table = DeclaredTable();
    const auto ignored = Rendering::FindIgnoredMaterialKeys(table.Properties, kThreeUnusedValues,
                                                            Rendering::MaterialKeyword::Transmission);
    ASSERT_EQ(ignored.size(), 3u);
    const std::vector<std::string> fileKeys{"tint", "transmissionColor", "enableTransmission", "specularIor"};

    std::vector<std::string> names;
    for (const Rendering::ShaderProperty* property : Editor::IgnoredKeysInFile(ignored, fileKeys))
        names.push_back(property->Name);
    EXPECT_EQ(names, (std::vector<std::string>{"transmissionColor", "specularIor"})) << Joined(names);
}

// Copy Shader Lines puts the declaration lines on the clipboard, one per value, through the UI
// manager's platform (a test platform here), and says "Copied" until the pointer leaves the button.
TEST(MaterialUndeclaredKeysNoticeLayout, CopyPutsTheShaderLinesOnTheClipboardAndSaysCopied)
{
    const auto table = DeclaredTable();
    auto root = std::make_unique<UIElement>();
    Editor::AddIgnoredKeysNotice(root.get(),
                                 Rendering::FindIgnoredMaterialKeys(table.Properties, kThreeUnusedValues,
                                                                    Rendering::MaterialKeyword::Transmission),
                                 kThreeUnusedValues, "water.glsl", "Glass.material", []() {});
    auto* copy = dynamic_cast<Button*>(FindByClass(root.get(), "inspector-notice-second-action"));
    ASSERT_NE(copy, nullptr);

    UITesting::FixedScalePlatform platform(1.0f);
    InspectorLayoutFixture fixture;
    fixture.ExtraSheets = kNoticeSheets;
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.Ui->SetPlatform(&platform);
    platform.SetClipboardText("the text on the clipboard before the click");

    Send(*copy, kEventButtonClick);
    EXPECT_EQ(platform.GetClipboardText(), "// @property float specularIor\n"
                                           "// @property color transmissionColor\n"
                                           "// @property float transmissionWeight");
    EXPECT_EQ(copy->GetText(), "Copied");
    Send(*copy, kEventMouseLeave);
    EXPECT_EQ(copy->GetText(), "Copy Shader Lines");
    fixture.Ui->SetPlatform(nullptr);
}

// At the narrow width the line keeps to three rows, or more to show its one name, for the four values
// the forward adapter can name, a list of ten and a name of forty letters: the names that fit, then
// "N more" in the link color. Every case stays inside its notice.
TEST(MaterialUndeclaredKeysNoticeLayout, ALongListKeepsToThreeRowsAndMarksTheRest)
{
    const auto table = DeclaredTable();
    MaterialPropertyMap properties = kThreeUnusedValues;
    properties["alphaCutoff"] = 0.3f;
    const auto ignored = Rendering::FindIgnoredMaterialKeys(
        table.Properties, properties, Rendering::MaterialKeyword::Transmission | Rendering::MaterialKeyword::AlphaTest);
    ASSERT_EQ(ignored.size(), 4u);
    auto four = std::make_unique<UIElement>();
    Editor::AddIgnoredKeysNotice(four.get(), ignored, properties, "water.glsl", "Glass.material", []() {});

    Editor::UnusedValuesNotice::Content ten;
    for (int index = 0; index < 10; ++index)
        ten.Names.push_back("customValue" + std::to_string(index));
    Editor::UnusedValuesNotice::Content longName;
    longName.Names = {"aMaterialValueNameThatIsFortyLettersLong", "specularIor"};

    struct Case
    {
        const char* Name;
        std::unique_ptr<UIElement> Root;
        bool MustCut;
    };
    Case cases[] = {{"four values", std::move(four), false},
                    {"ten values", RootWithLine(ten), true},
                    {"a forty-letter name", RootWithLine(longName), false}};
    for (Case& testCase : cases)
    {
        UIElement* notice = testCase.Root->GetChildren().front().get();
        UIElement* line = FindByClass(notice, kLineClass);
        ASSERT_NE(line, nullptr);
        InspectorLayoutFixture fixture;
        fixture.ViewportW = kNoticeWidthInNarrowInspector;
        fixture.ExtraSheets = kNoticeSheets;
        if (!fixture.Build(std::move(testCase.Root)))
            GTEST_SKIP() << fixture.Diagnostic;
        Settle(fixture);

        const std::string text = LineText(*line);
        ASSERT_GT(Rows(*line), 0) << testCase.Name << ": the line was not laid out; this test is vacuous";
        const size_t namesShown = WordsWithClass(*line, "markdown-code").size();
        EXPECT_GE(namesShown, 1u) << testCase.Name << ": the line shows no name: " << text;
        // Past three rows only to show the one name, however long it is.
        if (namesShown > 1)
        {
            EXPECT_LE(Rows(*line), Editor::UnusedValuesNotice::kMaxLines) << testCase.Name << ": " << text;
        }
        EXPECT_TRUE(Contains(*notice, *line)) << testCase.Name << ": the line leaves its notice";
        if (testCase.MustCut)
        {
            EXPECT_TRUE(text.ends_with(" more.")) << testCase.Name << ": " << text;
        }
        if (text.ends_with(" more."))
        {
            EXPECT_FALSE(WordsWithClass(*line, "unused-values-more").empty())
                << testCase.Name << ": 'N more' does not show that it holds more";
        }
    }
}

// A name wider than the line stays on one row and ends in an ellipsis inside the plate: a 28-letter
// name at the narrow width, and specularIor at the narrowest. The chip's box stays inside the line, and
// its style cuts the name with an ellipsis.
TEST(MaterialUndeclaredKeysNoticeLayout, ANameWiderThanTheLineEndsInAnEllipsisInsideThePlate)
{
    struct Case
    {
        const char* Name;
        uint32_t Width;
        std::string Key;
    };
    const Case cases[] = {{"a 28-letter name", kNoticeWidthInNarrowInspector, "transmissionWeightScaleBlend"},
                          {"specularIor at the narrowest width", kNoticeWidthInNarrowestInspector, "specularIor"}};
    for (const Case& testCase : cases)
    {
        Editor::UnusedValuesNotice::Content content;
        content.Names = {testCase.Key};
        auto root = RootWithLine(content);
        UIElement* line = FindByClass(root->GetChildren().front().get(), kLineClass);
        ASSERT_NE(line, nullptr);
        InspectorLayoutFixture fixture;
        fixture.ViewportW = testCase.Width;
        fixture.ExtraSheets = kNoticeSheets;
        if (!fixture.Build(std::move(root)))
            GTEST_SKIP() << fixture.Diagnostic;
        Settle(fixture);

        std::vector<Label*> labels;
        CollectLabels(*line, labels);
        const auto chip = std::find_if(labels.begin(), labels.end(),
                                       [](const Label* label) { return label->HasClass("markdown-code"); });
        ASSERT_NE(chip, labels.end()) << testCase.Name << ": the line shows no name";
        const auto count = std::find_if(labels.begin(), labels.end(),
                                        [](const Label* label) { return !label->HasClass("markdown-code"); });
        ASSERT_NE(count, labels.end());
        const float textWidth = fixture.Ui->MeasureTextWidth(**chip, (*chip)->GetText());
        ASSERT_GT(textWidth, (*chip)->GetLayoutWidth()) << testCase.Name << ": the name fits; this case is vacuous";
        EXPECT_LE(Right(**chip), Right(*line) + kLayoutTolerance) << testCase.Name << ": the name leaves the line";
        EXPECT_LT((*chip)->GetLayoutHeight(), 2.0f * (*count)->GetLayoutHeight())
            << testCase.Name << ": the name wraps onto a second row";
        const ResolvedStyle& style = (*chip)->GetResolvedStyle();
        EXPECT_EQ(style.Visual.TextOverflow, TextOverflowMode::Ellipsis) << testCase.Name;
        EXPECT_NE(style.Layout.Overflow, Overflow::Visible) << testCase.Name << ": the cut name is drawn past its box";
    }
}

// At the default and the narrow Inspector width the line and both buttons stay inside the notice,
// the notice inside its pane, two names at least show at the default width and one at the narrow
// width, and each button is wide enough for its label.
TEST(MaterialUndeclaredKeysNoticeLayout, TheLineAndBothButtonsFitAtTheDefaultAndTheNarrowWidth)
{
    const auto table = DeclaredTable();
    const auto ignored = Rendering::FindIgnoredMaterialKeys(table.Properties, kThreeUnusedValues,
                                                            Rendering::MaterialKeyword::Transmission);

    for (const uint32_t width : {kNoticeWidthInNarrowInspector, kNoticeWidthInDefaultInspector})
    {
        auto root = std::make_unique<UIElement>();
        Editor::AddIgnoredKeysNotice(root.get(), ignored, kThreeUnusedValues, "water.glsl", "Glass.material",
                                     []() {});
        UIElement* notice = root->GetChildren().front().get();
        UIElement* line = FindByClass(notice, kLineClass);
        auto* remove = dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-action"));
        auto* copy = dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-second-action"));
        ASSERT_NE(line, nullptr);
        ASSERT_NE(remove, nullptr);
        ASSERT_NE(copy, nullptr);
        InspectorLayoutFixture fixture;
        fixture.ViewportW = width;
        fixture.ExtraSheets = kNoticeSheets;
        if (!fixture.Build(std::move(root)))
            GTEST_SKIP() << fixture.Diagnostic;
        Settle(fixture);

        EXPECT_LE(Right(*notice), static_cast<float>(width) + kLayoutTolerance)
            << width << " px: the notice leaves its pane";
        EXPECT_TRUE(Contains(*notice, *line)) << width << " px: the line leaves the notice";
        EXPECT_TRUE(Contains(*notice, *remove)) << width << " px: Remove Unused Values leaves the notice";
        EXPECT_TRUE(Contains(*notice, *copy)) << width << " px: Copy Shader Lines leaves the notice";
        // The plate ends under its lowest part, as tall as what it holds after the line's fit.
        const float lowest = std::max({Bottom(*line), Bottom(*remove), Bottom(*copy)});
        EXPECT_LE(Bottom(*notice), lowest + kPlateBottomSpace) << width << " px: the notice is taller than it holds";
        const size_t namesShown = WordsWithClass(*line, "markdown-code").size();
        EXPECT_LE(Rows(*line), Editor::UnusedValuesNotice::kMaxLines + (namesShown == 1 ? 1 : 0)) << width << " px";
        // The card's opening leaves room for two of the three names at the default width.
        EXPECT_GE(namesShown, width == kNoticeWidthInDefaultInspector ? 2u : 1u)
            << width << " px: too few names show: " << LineText(*line);
        // Buttons on rows of their own fill the plate, so no label runs over a border.
        if (copy->GetLayoutY() >= Bottom(*remove) - kLayoutTolerance)
        {
            for (Button* button : {remove, copy})
            {
                EXPECT_NEAR(button->GetLayoutWidth(), line->GetLayoutWidth(), 1.0f)
                    << width << " px: " << button->GetText() << " is stacked but not at the plate's width";
            }
        }
        for (Button* button : {remove, copy})
        {
            Label* label = LabelOf(*button);
            ASSERT_NE(label, nullptr);
            const float textWidth = fixture.Ui->MeasureTextWidth(*label, button->GetText());
            ASSERT_GT(textWidth, 0.0f) << "the button measured no text; this test is vacuous";
            EXPECT_GE(label->GetLayoutWidth() + kLayoutTolerance, textWidth)
                << width << " px: " << button->GetText() << " is cut";
            EXPECT_TRUE(Contains(*button, *label)) << width << " px: " << button->GetText() << " leaves its button";
        }
    }
}

TEST(MaterialUndeclaredKeysNotice, UnknownKeyGetsTheNearestDeclaredName)
{
    const auto table = DeclaredTable();
    const auto lines = Rendering::UnknownKeyLines({"tnit"}, {"tint"}, &table);
    ASSERT_EQ(lines.size(), 1u) << Joined(lines);
    EXPECT_EQ(lines[0], "Unknown key: tnit. Did you mean tint?");
}

TEST(MaterialUndeclaredKeysNotice, TheFillsKeysAreNoUnknownKeys)
{
    // The parse-time fill writes these into every StandardPBR document, the adapter reads
    // among them; whether the shader ignores an adapter read is the other notice's question.
    const auto table = DeclaredTable();
    const MaterialDocument filled = MaterialDocument::CreateDefaultPBR("");
    std::vector<std::string> keys;
    for (const auto& [key, value] : filled.properties)
        keys.push_back(key);
    const auto lines = Rendering::UnknownKeyLines(keys, {"tint"}, &table);
    EXPECT_TRUE(lines.empty()) << Joined(lines);
}

TEST(MaterialUndeclaredKeysNotice, NoTableMeansNearestNameLinesOnly)
{
    // The legacy project-surface path has no declared-property table.
    const auto lines = Rendering::UnknownKeyLines({"customGlow"}, {}, nullptr);
    ASSERT_EQ(lines.size(), 1u) << Joined(lines);
    EXPECT_EQ(lines[0], "Unknown key: customGlow.");
}

// A surface that declares nothing still reads the four generic lanes as Mat.uUser*, and
// MaterialRegistry wires user0..15 / userVec0..3 to them, so they are no unknown keys there.
TEST(MaterialUndeclaredKeysNotice, GenericLaneKeysAreNotUndeclaredOnAnUndeclaredSurface)
{
    const std::vector<std::string> keys{"user0", "user15", "userVec3"};
    EXPECT_TRUE(Rendering::UnknownKeyLines(keys, {}, nullptr).empty())
        << Joined(Rendering::UnknownKeyLines(keys, {}, nullptr));
}

// Only the generic lanes themselves. A name that merely starts with "user" is a
// key nothing wires, and the reader still needs to be told.
TEST(MaterialUndeclaredKeysNotice, ANameThatOnlyLooksGenericIsStillReported)
{
    const std::vector<std::string> lines = Rendering::UnknownKeyLines({"userScale"}, {}, nullptr);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines.front().find("userScale"), std::string::npos);
}

// A declared surface replaces the lane-name wiring wholesale, so there the
// generic keys really do store nothing — the exemption must not follow them.
TEST(MaterialUndeclaredKeysNotice, GenericLaneKeysAreUndeclaredOnADeclaredSurface)
{
    const Rendering::ShaderPropertyTable table = DeclaredTable();
    const std::vector<std::string> lines = Rendering::UnknownKeyLines({"user0"}, {"tint"}, &table);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines.front().find("user0"), std::string::npos);
}
