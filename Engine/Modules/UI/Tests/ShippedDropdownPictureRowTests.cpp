// A dropdown whose options carry pictures, as the editor ships it: the row layout
// comes from UI/controls/DropdownPictureRow.uxml and the control's own sheet from
// UI/controls/Dropdown.css, both through the asset manager over the staged Assets/
// tree, with the theme loaded globally the way the editor loads it. Each popup row
// holds the picture at its fixed size with the name and one line of text beside it,
// the closed header keeps the height of every other field, and a list without
// pictures keeps its text rows. An entry of a list that fits its content stays on
// one line, and an entry wider than the window ends in an ellipsis. A text row's
// name and description touch, with more space around the pair than inside it, and
// the description of the hovered row reads on its plate.

#include "IsolatedUIFixture.h"
#include "UIRgTestHarness.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/ApplicationPaths.h"
#include "FileSystem/FileReadQueue.h"
#include "Input/KeyCodes.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Internal/DropdownAccess.h"
#include "UI/ITextMeasurable.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

// The picture frame controls/Dropdown.css gives a picture row, in logical px.
constexpr float kPictureWidth = 72.0f;
constexpr float kPictureHeight = 48.0f;
// The picture row's vertical padding and the gap after the picture.
constexpr float kPictureRowPadding = 4.0f;
constexpr float kPictureGap = 10.0f;
// The header's picture, sized to its text line.
constexpr float kHeaderPictureWidth = 24.0f;
constexpr float kHeaderPictureHeight = 16.0f;
// The padding above and below a text row's name and description pair, inside its column.
constexpr float kTextPairPadding = 2.0f;
constexpr float kTolerance = 0.5f;

std::string ReadStagedFile(const char* relative)
{
    std::ifstream in(ApplicationPaths::GetExecutableDirectory() / "Assets" / "UI" / relative, std::ios::binary);
    if (!in)
        return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// The low byte of `value` as a linear-light channel (the sRGB transfer of WCAG 2).
float LinearChannel(uint32_t value)
{
    const float encoded = static_cast<float>(value & 0xFFu) / 255.0f;
    return encoded <= 0.03928f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
}

// WCAG relative luminance of an opaque ARGB color.
float RelativeLuminance(uint32_t argb)
{
    return 0.2126f * LinearChannel(argb >> 16) + 0.7152f * LinearChannel(argb >> 8) + 0.0722f * LinearChannel(argb);
}

// `top` (ARGB, its alpha times `opacity`) drawn over the opaque `bottom`.
uint32_t Over(uint32_t top, uint32_t bottom, float opacity = 1.0f)
{
    const float alpha = static_cast<float>(top >> 24) / 255.0f * opacity;
    uint32_t out = 0xFF000000u;
    for (int shift = 0; shift <= 16; shift += 8)
    {
        const float a = static_cast<float>((top >> shift) & 0xFFu);
        const float b = static_cast<float>((bottom >> shift) & 0xFFu);
        out |= static_cast<uint32_t>(std::lround(a * alpha + b * (1.0f - alpha))) << shift;
    }
    return out;
}

float ContrastRatio(uint32_t first, uint32_t second)
{
    const float a = RelativeLuminance(first);
    const float b = RelativeLuminance(second);
    return (std::max(a, b) + 0.05f) / (std::min(a, b) + 0.05f);
}

UIElement* ChildWithClass(const UIElement& parent, const char* className)
{
    for (const auto& child : parent.GetChildren())
    {
        if (child->HasClass(className))
            return child.get();
    }
    return nullptr;
}

// Two inspector-width fields side by side under a manager over the staged Assets/
// tree, mounted as the editor source: a picture list (through Dropdown::SetOptions,
// the way an inspector row declares one) and a text list, both open.
class PictureDropdownFixture
{
  public:
    // False with the reason when the host has no device (a skip) or the staged
    // files are missing (a failure: the test would measure nothing).
    bool Init(std::string* skipReason, std::string* failure)
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
        {
            *skipReason = "No Vulkan device available";
            return false;
        }
        UIRegistration::RegisterBuiltInControls();

        namespace fs = std::filesystem;
        const fs::path assetRoot = ApplicationPaths::GetExecutableDirectory() / "Assets";
        const fs::path scratch = fs::temp_directory_path() / "ui_dropdown_picture_row_tests";
        std::error_code ec;
        fs::remove_all(scratch, ec);
        fs::create_directories(scratch, ec);
        if (ReadStagedFile("controls/DropdownPictureRow.uxml").empty() || ReadStagedFile("controls/Dropdown.css").empty())
        {
            *failure = "controls/DropdownPictureRow.uxml or controls/Dropdown.css is not staged next to the test exe";
            return false;
        }

        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        m_ReadQueue = std::make_unique<FileSystem::FileReadQueue>(*m_Pool);
        if (!m_Assets.Initialize(assetRoot, m_ReadQueue.get(), scratch / "AssetDatabase.assetdb",
                                 scratch / ".Cache" / "AssetDatabase"))
        {
            *failure = "AssetManager init failed";
            return false;
        }
        AssetSourceDesc editorSource{};
        editorSource.Alias = std::string(kAssetSourceAliasEditor);
        editorSource.Root = assetRoot;
        if (!m_Assets.RegisterSource(editorSource))
        {
            *failure = "editor source registration failed";
            return false;
        }
        m_Assets.WaitForStartupScan(kAssetSourceAliasProject);
        m_Assets.WaitForStartupScan(kAssetSourceAliasEditor);

        m_Rg = std::make_unique<UiRgHarness>(m_Device);
        m_Ui = std::make_unique<UIManager>(m_Device, &m_Assets);
        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        m_Ui->SetRoot(std::move(root));

        // The theme is global in the editor; the control's own sheet comes through the control.
        const std::string theme = ReadStagedFile("theme/tokens.css") + "\n" + ReadStagedFile("theme/widgets.css") + R"(
#root { display: flex; flex-direction: row; width: 800px; height: 600px; }
.picture-host { width: 300px; }
.plain-host { width: 300px; margin-left: 40px; }
)";
        Stylesheet sheet{};
        if (!UIParsing::CSSParser::ParseStylesFromString(theme, sheet))
        {
            *failure = "theme stylesheet did not parse";
            return false;
        }
        m_Ui->AddStylesheet(std::make_shared<const Stylesheet>(sheet));

        auto pictures = std::make_unique<Dropdown>();
        pictures->AddClass("picture-host");
        pictures->SetOptions({
            {"vivid", "Vivid", {}, {}, "probe-picture-vivid", "Bright stars glow, with four thin spikes."},
            {"physical", "Physical", {}, {}, "probe-picture-physical"},
        });
        Pictures = pictures.get();
        m_Ui->GetRootElement()->AddChild(std::move(pictures));
        auto plain = std::make_unique<Dropdown>();
        plain->AddClass("plain-host");
        plain->SetOptionsFromString("Point,Sparkle");
        Plain = plain.get();
        m_Ui->GetRootElement()->AddChild(std::move(plain));
        Settle();
        Pictures->OpenMenuUi();
        Plain->OpenMenuUi();
        Settle();
        return true;
    }

    void Settle()
    {
        for (int frame = 0; frame < 4; ++frame)
        {
            m_Ui->Update(0.016f, /*interactive=*/true);
            DriveUiRender(*m_Ui, *m_Rg);
        }
    }

    // Puts the pointer over the middle of `element` and lets the hover settle.
    void PointAt(const UIElement& element)
    {
        m_Ui->OnMouseMove(element.GetLayoutX() + 0.5f * element.GetLayoutWidth(),
                          element.GetLayoutY() + 0.5f * element.GetLayoutHeight());
        Settle();
    }

    UIManager& Manager() { return *m_Ui; }

    Dropdown* Pictures = nullptr;
    Dropdown* Plain = nullptr;

  private:
    // First member: destroyed last, after this fixture's UIManager released its buffers.
    SharedDeviceReleaseRetirement m_ReleaseRetirement;
    Rendering::IDevice* m_Device = nullptr;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    std::unique_ptr<FileSystem::FileReadQueue> m_ReadQueue;
    AssetManager m_Assets;
    std::unique_ptr<UiRgHarness> m_Rg;
    std::unique_ptr<UIManager> m_Ui;
};

#define PICTURE_DROPDOWN_FIXTURE(fx)                                                                                   \
    PictureDropdownFixture fx;                                                                                         \
    {                                                                                                                  \
        std::string skipReason;                                                                                        \
        std::string failure;                                                                                           \
        if (!fx.Init(&skipReason, &failure))                                                                           \
        {                                                                                                              \
            if (!skipReason.empty())                                                                                   \
                GTEST_SKIP() << skipReason;                                                                            \
            FAIL() << failure;                                                                                         \
        }                                                                                                              \
    }

} // namespace

TEST(ShippedDropdownPictureRowTests, APictureRowShowsThePictureWithTheTextBesideIt)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);

    const auto& rows = DropdownAccess::ItemRows(*fixture.Pictures);
    ASSERT_EQ(rows.size(), 2u);
    const char* pictures[] = {"probe-picture-vivid", "probe-picture-physical"};
    const char* names[] = {"Vivid", "Physical"};
    for (size_t i = 0; i < rows.size(); ++i)
    {
        const UIElement& row = *rows[i];
        EXPECT_TRUE(row.HasClass("dropdown-item-picture")) << "row " << i;
        const UIElement* picture = ChildWithClass(row, "dropdown-item-picture-image");
        const UIElement* column = ChildWithClass(row, "dropdown-item-text");
        ASSERT_NE(picture, nullptr) << "row " << i;
        ASSERT_NE(column, nullptr) << "row " << i;
        EXPECT_TRUE(picture->HasClass(pictures[i])) << "row " << i;
        EXPECT_FALSE(picture->GetResolvedStyle().Visual.BackgroundImage.HasTint) << "row " << i << " draws untinted";
        auto* name = dynamic_cast<const Label*>(ChildWithClass(*column, "dropdown-item-label"));
        ASSERT_NE(name, nullptr) << "row " << i;
        EXPECT_EQ(name->GetText(), names[i]);

        EXPECT_NEAR(picture->GetLayoutWidth(), kPictureWidth, kTolerance) << "row " << i;
        EXPECT_NEAR(picture->GetLayoutHeight(), kPictureHeight, kTolerance) << "row " << i;
        // The picture sets the row's height; the text does not stretch it.
        EXPECT_NEAR(row.GetLayoutHeight(), kPictureHeight + 2.0f * kPictureRowPadding, kTolerance) << "row " << i;
        EXPECT_NEAR(picture->GetLayoutY(), row.GetLayoutY() + kPictureRowPadding, kTolerance) << "row " << i;

        // The text sits beside the picture, inside the row, centered on it.
        EXPECT_NEAR(column->GetLayoutX(), picture->GetLayoutX() + kPictureWidth + kPictureGap, kTolerance) << "row " << i;
        EXPECT_LE(column->GetLayoutX() + column->GetLayoutWidth(), row.GetLayoutX() + row.GetLayoutWidth() + kTolerance);
        const float columnMiddle = column->GetLayoutY() + 0.5f * column->GetLayoutHeight();
        const float pictureMiddle = picture->GetLayoutY() + 0.5f * kPictureHeight;
        EXPECT_NEAR(columnMiddle, pictureMiddle, 1.0f) << "row " << i;
    }

    // The name above the line that says what the option does, each on one line.
    const UIElement& column = *ChildWithClass(*rows[0], "dropdown-item-text");
    const UIElement* name = ChildWithClass(column, "dropdown-item-label");
    auto* description = dynamic_cast<const Label*>(ChildWithClass(column, "dropdown-item-description"));
    ASSERT_NE(name, nullptr);
    ASSERT_NE(description, nullptr);
    EXPECT_EQ(description->GetText(), "Bright stars glow, with four thin spikes.");
    EXPECT_GE(description->GetLayoutY(), name->GetLayoutY() + name->GetLayoutHeight() - kTolerance);
    EXPECT_LT(description->GetLayoutHeight(), 1.5f * name->GetLayoutHeight()) << "the description wrapped";
    EXPECT_GE(description->GetResolvedStyle().Visual.FontSize, 12.0f);
    EXPECT_EQ(ChildWithClass(*ChildWithClass(*rows[1], "dropdown-item-text"), "dropdown-item-description"), nullptr)
        << "an option without a description draws no empty line";
}

TEST(ShippedDropdownPictureRowTests, TheOptionColorLandsOnTheName)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    fixture.Pictures->SetOptions({{"a", "Selected", "#ff0000", {}, "probe-picture-vivid"},
                                  {"b", "Resting", "#00ff00", {}, "probe-picture-physical", "One line."}});
    fixture.Pictures->CloseMenuUi();
    fixture.Pictures->OpenMenuUi();
    fixture.Settle();

    const auto& rows = DropdownAccess::ItemRows(*fixture.Pictures);
    ASSERT_EQ(rows.size(), 2u);
    const UIElement* column = ChildWithClass(*rows[1], "dropdown-item-text");
    ASSERT_NE(column, nullptr);
    auto* restingName = dynamic_cast<Label*>(ChildWithClass(*column, "dropdown-item-label"));
    ASSERT_NE(restingName, nullptr);
    EXPECT_EQ(restingName->Style().Get(Style::Color), 0xff00ff00u);
    EXPECT_FALSE(rows[1]->Style().Get(Style::Color).has_value()) << "the color belongs on the name, not the row";
}

TEST(ShippedDropdownPictureRowTests, TheHeaderPictureKeepsTheFieldHeight)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);

    const UIElement* header = fixture.Pictures->GetHeaderContainer();
    const UIElement* picture = ChildWithClass(*header, "dropdown-header-picture");
    ASSERT_NE(picture, nullptr);
    EXPECT_NEAR(picture->GetLayoutWidth(), kHeaderPictureWidth, kTolerance);
    EXPECT_NEAR(picture->GetLayoutHeight(), kHeaderPictureHeight, kTolerance);
    EXPECT_FALSE(picture->GetResolvedStyle().Visual.BackgroundImage.HasTint) << "the header picture draws untinted";
    // A picture list sits in an inspector row beside text lists: same height.
    EXPECT_NEAR(header->GetLayoutHeight(), fixture.Plain->GetHeaderContainer()->GetLayoutHeight(), kTolerance);
    // The label follows the picture.
    EXPECT_GE(fixture.Pictures->GetHeaderLabel()->GetLayoutX(), picture->GetLayoutX() + kHeaderPictureWidth);
}

TEST(ShippedDropdownPictureRowTests, AListWithoutPicturesKeepsItsTextRows)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);

    const auto& rows = DropdownAccess::ItemRows(*fixture.Plain);
    ASSERT_EQ(rows.size(), 2u);
    for (const Label* row : rows)
    {
        EXPECT_FALSE(row->HasClass("dropdown-item-picture"));
        EXPECT_TRUE(row->GetChildren().empty()) << "a text row is its own text";
        // One 13 px line and the row's 2 px padding: far below a picture row.
        EXPECT_LT(row->GetLayoutHeight(), kPictureHeight);
        EXPECT_GT(row->GetLayoutHeight(), 12.0f);
    }
    EXPECT_EQ(ChildWithClass(*fixture.Plain->GetHeaderContainer(), "dropdown-header-picture"), nullptr);
}

TEST(ShippedDropdownPictureRowTests, AnAutoWidthListShowsEachEntryOnOneLine)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    // A header narrower than the longest word of an entry.
    fixture.Plain->Style().Set(Style::Width, StyleLength::Px(60.0f));
    fixture.Plain->SetAutoWidthPopup(true);
    fixture.Plain->SetOptionsFromString("Point,Claude (Subscription)");
    fixture.Plain->CloseMenuUi();
    fixture.Plain->OpenMenuUi();
    fixture.Settle();

    const auto& rows = DropdownAccess::ItemRows(*fixture.Plain);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_NEAR(rows[1]->GetLayoutHeight(), rows[0]->GetLayoutHeight(), kTolerance) << "the long entry wrapped";
}

TEST(ShippedDropdownPictureRowTests, AnEntryWiderThanTheWindowEndsInAnEllipsis)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    const std::string longName(200, 'W');
    fixture.Plain->SetAutoWidthPopup(true);
    fixture.Plain->SetOptionsFromLabels({"Point", longName}, 0);
    fixture.Pictures->SetOptions({{"vivid", longName, {}, {}, "probe-picture-vivid"}});
    for (Dropdown* dropdown : {fixture.Plain, fixture.Pictures})
    {
        dropdown->CloseMenuUi();
        dropdown->OpenMenuUi();
    }
    fixture.Settle();

    // The fixture's window is 800 px wide.
    const auto& plainRows = DropdownAccess::ItemRows(*fixture.Plain);
    ASSERT_EQ(plainRows.size(), 2u);
    EXPECT_LE(fixture.Plain->GetItemsContainer()->GetWindowRect().Right(), 800.0f + kTolerance);
    EXPECT_NEAR(plainRows[1]->GetLayoutHeight(), plainRows[0]->GetLayoutHeight(), kTolerance) << "the entry wrapped";
    const Label* plainRow = plainRows[1];
    ASSERT_NE(plainRow, nullptr);
    ASSERT_NE(plainRow->GetTextMeasurable(), nullptr);
    EXPECT_TRUE(plainRow->GetTextMeasurable()->WasLastRunEllipsized()) << "a text row ends in an ellipsis";

    const auto& pictureRows = DropdownAccess::ItemRows(*fixture.Pictures);
    ASSERT_EQ(pictureRows.size(), 1u);
    EXPECT_LE(fixture.Pictures->GetItemsContainer()->GetWindowRect().Right(), 800.0f + kTolerance);
    const UIElement* column = ChildWithClass(*pictureRows[0], "dropdown-item-text");
    ASSERT_NE(column, nullptr);
    const UIElement* name = ChildWithClass(*column, "dropdown-item-label");
    ASSERT_NE(name, nullptr);
    ASSERT_NE(name->GetTextMeasurable(), nullptr);
    EXPECT_TRUE(name->GetTextMeasurable()->WasLastRunEllipsized()) << "the name of a picture row ends in an ellipsis";
}

TEST(ShippedDropdownPictureRowTests, ATextRowWithADescriptionShowsItUnderTheName)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    fixture.Plain->SetAutoWidthPopup(true);
    fixture.Plain->SetOptions({{"auto", "Auto", {}, {}, {}, "Picks by the brush position."}, {"a", "Target A"}});
    fixture.Plain->CloseMenuUi();
    fixture.Plain->OpenMenuUi();
    fixture.Settle();

    const auto& rows = DropdownAccess::ItemRows(*fixture.Plain);
    ASSERT_EQ(rows.size(), 2u);
    const UIElement* column = ChildWithClass(*rows[0], "dropdown-item-text");
    ASSERT_NE(column, nullptr) << "the row with a description has no text column";
    auto* name = dynamic_cast<const Label*>(ChildWithClass(*column, "dropdown-item-label"));
    auto* description = dynamic_cast<const Label*>(ChildWithClass(*column, "dropdown-item-description"));
    ASSERT_NE(name, nullptr);
    ASSERT_NE(description, nullptr);
    EXPECT_EQ(name->GetText(), "Auto");
    EXPECT_EQ(description->GetText(), "Picks by the brush position.");
    EXPECT_GE(description->GetLayoutY(), name->GetLayoutY() + name->GetLayoutHeight() - kTolerance);
    EXPECT_LT(description->GetLayoutHeight(), 1.5f * name->GetLayoutHeight()) << "the description wrapped";
    EXPECT_GE(description->GetResolvedStyle().Visual.FontSize, 12.0f);
    EXPECT_GT(rows[0]->GetLayoutHeight(), rows[1]->GetLayoutHeight()) << "the description has no line of its own";
    EXPECT_TRUE(rows[1]->GetChildren().empty()) << "a row without a description is its own text";
}

TEST(ShippedDropdownPictureRowTests, ATextRowsNameAndDescriptionReadAsOnePair)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    fixture.Plain->SetAutoWidthPopup(true);
    fixture.Plain->SetOptions({{"auto", "Auto", {}, {}, {}, "Picks by the brush position."}, {"a", "Target A"}});
    fixture.Plain->CloseMenuUi();
    fixture.Plain->OpenMenuUi();
    fixture.Settle();

    const auto& rows = DropdownAccess::ItemRows(*fixture.Plain);
    ASSERT_EQ(rows.size(), 2u);
    const UIElement* column = ChildWithClass(*rows[0], "dropdown-item-text");
    ASSERT_NE(column, nullptr);
    const UIElement* name = ChildWithClass(*column, "dropdown-item-label");
    const UIElement* description = ChildWithClass(*column, "dropdown-item-description");
    ASSERT_NE(name, nullptr);
    ASSERT_NE(description, nullptr);

    // No gap inside the pair, and padding above and below it inside its column.
    const float nameBottom = name->GetLayoutY() + name->GetLayoutHeight();
    EXPECT_NEAR(description->GetLayoutY(), nameBottom, kTolerance) << "a gap between the name and its description";
    EXPECT_NEAR(name->GetLayoutY() - column->GetLayoutY(), kTextPairPadding, kTolerance);
    const float descriptionBottom = description->GetLayoutY() + description->GetLayoutHeight();
    const float columnBottom = column->GetLayoutY() + column->GetLayoutHeight();
    EXPECT_NEAR(columnBottom - descriptionBottom, kTextPairPadding, kTolerance);
    // So the space between two rows is larger than the space inside the pair.
    EXPECT_GT(rows[1]->GetLayoutY() - descriptionBottom, description->GetLayoutY() - nameBottom + kTolerance);
}

// The line under a choice's name explains the choice, so it reads on the one row the user is about
// to choose: on the hovered row's accent plate it keeps at least the 4.5:1 contrast of body text.
TEST(ShippedDropdownPictureRowTests, TheLineUnderTheHoveredChoiceReadsOnItsPlate)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    fixture.Plain->SetOptions({{"time", "After a time", {}, {}, {}, "Fires after the state runs for Time."},
                               {"event", "On an event", {}, {}, {}, "Fires when the agent gets the Event."}});
    fixture.Plain->CloseMenuUi();
    fixture.Plain->OpenMenuUi();
    fixture.Settle();

    const UIElement* items = fixture.Plain->GetItemsContainer();
    const auto& rows = DropdownAccess::ItemRows(*fixture.Plain);
    ASSERT_EQ(rows.size(), 2u);
    const UIElement* column = ChildWithClass(*rows[0], "dropdown-item-text");
    ASSERT_NE(column, nullptr);
    const UIElement* description = ChildWithClass(*column, "dropdown-item-description");
    ASSERT_NE(description, nullptr);
    fixture.PointAt(*rows[0]);

    const uint32_t popup = Over(items->GetResolvedStyle().Visual.BackgroundColor, 0xFF000000u);
    const uint32_t plate = Over(rows[0]->GetResolvedStyle().Visual.BackgroundColor, popup);
    ASSERT_NE(plate, popup) << "the pointed-at row shows no plate; the test is vacuous";
    const VisualStyle& line = description->GetResolvedStyle().Visual;
    const uint32_t text = Over(line.Color, plate, line.Opacity);
    EXPECT_GE(ContrastRatio(text, plate), 4.5f) << "the line under the hovered choice does not read on its plate";
}

// Stepping with the arrow keys paints the same accent plate and legible description contrast on the active row.
TEST(ShippedDropdownPictureRowTests, AKeyboardHighlightedRowReadsOnItsAccentPlate)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    fixture.Plain->SetOptions({{"time", "After a time", {}, {}, {}, "Fires after the state runs for Time."},
                               {"event", "On an event", {}, {}, {}, "Fires when the agent gets the Event."}});
    fixture.Plain->CloseMenuUi();
    fixture.Manager().FocusElement(fixture.Plain);
    fixture.Plain->OpenMenuUi();
    fixture.Settle();

    constexpr int kKeyActionPress = 1;
    fixture.Manager().OnKey(Input::kKeyCode_Down, kKeyActionPress, 0);
    fixture.Settle();

    const UIElement* items = fixture.Plain->GetItemsContainer();
    const auto& rows = DropdownAccess::ItemRows(*fixture.Plain);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_TRUE(rows[1]->HasClass("dropdown-item-highlighted"));
    const UIElement* column = ChildWithClass(*rows[1], "dropdown-item-text");
    ASSERT_NE(column, nullptr);
    const UIElement* description = ChildWithClass(*column, "dropdown-item-description");
    ASSERT_NE(description, nullptr);

    const uint32_t popup = Over(items->GetResolvedStyle().Visual.BackgroundColor, 0xFF000000u);
    const uint32_t plate = Over(rows[1]->GetResolvedStyle().Visual.BackgroundColor, popup);
    ASSERT_NE(plate, popup) << "the keyboard-highlighted row shows no plate";
    const VisualStyle& line = description->GetResolvedStyle().Visual;
    const uint32_t text = Over(line.Color, plate, line.Opacity);
    EXPECT_GE(ContrastRatio(text, plate), 4.5f) << "the highlighted row description does not read on its plate";
}

// One row of an open list is lit. The list opens with its selected row lit, a pointer that moves onto a row lights that
// row, and when the keys move the light away, the row under the still pointer shows no plate and keeps the look of its
// kind: an action row keeps its accent text.
TEST(ShippedDropdownPictureRowTests, OneRowOfAnOpenListIsLit)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    Dropdown::Option make{"new", "New Target"};
    make.action = true;
    fixture.Plain->CloseMenuUi();
    // The field keeps its own height, as in an inspector row, so its list opens into the window below it.
    fixture.Plain->Style()
        .Set(Style::Position, PositionType::Absolute)
        .Set(Style::PositionLeft, StyleLength::Px(40.0f))
        .Set(Style::PositionTop, StyleLength::Px(20.0f))
        .Set(Style::Width, StyleLength::Px(220.0f));
    fixture.Plain->SetOptions({{"a", "Target A"}, {"b", "Target B"}, make}, 0);
    fixture.Settle();
    fixture.Manager().FocusElement(fixture.Plain);
    fixture.Plain->OpenMenuUi();
    fixture.Settle();

    const auto& rows = DropdownAccess::ItemRows(*fixture.Plain);
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_TRUE(rows[0]->HasClass("dropdown-item-highlighted")) << "the selected row is not lit when the list opens";
    const Label& action = *rows[2];
    const uint32_t accent = action.GetResolvedStyle().Visual.Color;

    fixture.PointAt(action);
    EXPECT_TRUE(action.HasClass("dropdown-item-highlighted")) << "the row under the moved pointer is not lit";
    EXPECT_FALSE(rows[0]->HasClass("dropdown-item-highlighted")) << "two rows hold the highlight";
    const uint32_t lit = action.GetResolvedStyle().Visual.BackgroundColor;
    ASSERT_NE(lit >> 24, 0u) << "the lit row has no plate; the test is vacuous";

    constexpr int kKeyActionPress = 1;
    fixture.Manager().OnKey(Input::kKeyCode_Up, kKeyActionPress, 0);
    fixture.Settle();
    ASSERT_TRUE(rows[1]->HasClass("dropdown-item-highlighted"));
    EXPECT_EQ(rows[1]->GetResolvedStyle().Visual.BackgroundColor, lit) << "the row the keys moved to is not lit";
    EXPECT_EQ(action.GetResolvedStyle().Visual.BackgroundColor >> 24, 0u) << "the row under the pointer is lit too";
    EXPECT_EQ(action.GetResolvedStyle().Visual.Color, accent) << "the action row lost its accent under the pointer";
}

// With shipped editor CSS, a long dropdown in the lower half opens upward inside the window and scrolls vertically only.
TEST(ShippedDropdownPictureRowTests, ALongShippedListStaysInsideTheWindowAndScrollsVerticallyOnly)
{
    PICTURE_DROPDOWN_FIXTURE(fixture);
    constexpr int kOptionCount = 24;
    std::vector<std::string> labels;
    labels.reserve(kOptionCount);
    for (int index = 0; index < kOptionCount; ++index)
        labels.push_back("Debug Mode Entry " + std::to_string(index));

    fixture.Plain->CloseMenuUi();
    fixture.Plain->Style()
        .Set(Style::Position, PositionType::Absolute)
        .Set(Style::PositionLeft, StyleLength::Px(40.0f))
        .Set(Style::PositionTop, StyleLength::Px(360.0f))
        .Set(Style::Width, StyleLength::Px(220.0f));
    fixture.Plain->SetOptionsFromLabels(labels, 0);
    fixture.Settle();

    fixture.Plain->OpenMenuUi();
    fixture.Settle();

    ASSERT_TRUE(fixture.Plain->HasClass("open-upward"));
    const Mathematics::Rect headerBox = fixture.Plain->GetWindowRect();
    const Mathematics::Rect popupBox = fixture.Plain->GetItemsContainer()->GetWindowRect();
    EXPECT_GE(popupBox.Y, 0.0f);
    EXPECT_LE(popupBox.Bottom(), headerBox.Y + kTolerance);

    ScrollView* scroll = DropdownAccess::ItemsScrollView(*fixture.Plain);
    ASSERT_NE(scroll, nullptr);
    EXPECT_GT(scroll->GetContentHeight(), scroll->GetViewportHeight());
    ASSERT_NE(scroll->GetVerticalScrollbar(), nullptr);
    EXPECT_NE(scroll->GetVerticalScrollbar()->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);
    ASSERT_NE(scroll->GetHorizontalScrollbar(), nullptr);
    EXPECT_EQ(scroll->GetHorizontalScrollbar()->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);
}
