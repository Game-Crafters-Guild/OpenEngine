#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

#include "Rendering/Core/Device.h"
#include "UIRgTestHarness.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/DoubleField.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"
#include "UIManager/UIManager_Internal.h"
#include "UIManager/UIRenderCacheAccess.h"

using namespace GameEngine;
using namespace GameEngine::Rendering;
using RenderCache = UIRenderCacheAccess::RenderCache;

// An element's own glyphs are emitted before its overflow clip is pushed for
// children, so containment of overflowing text relies on the self-clip path
// in EmitTextPrimitives. These tests pin that behavior for TextInput-backed
// fields: a value at rest shows a form that fits its box and costs no slot,
// the focused editing text that does not fit clips to the editor's box (lazily
// allocating the element's clip slot), drains preserve the self-clip, and the
// focused text scrolls to keep the caret visible.

namespace
{

class InspectableFloatField : public FloatField
{
public:
    const std::string& EditorText() const { return GetEditorText(); }
};

struct FieldFixture
{
    // First member: destroyed last, after this fixture's UIManager released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    IDevice* Dev = nullptr;
    std::unique_ptr<UIManager> Ui;
    std::unique_ptr<UiRgHarness> Rg;
    FloatField* Field = nullptr;
    FloatField* OtherField = nullptr;
    TextInput* Input = nullptr;

    bool Init(float value, float fieldWidthPx = 40.0f)
    {
        Dev = SharedHeadlessDevice();
        if (!Dev)
            return false;

        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        auto field = std::make_unique<FloatField>();
        Field = field.get();
        field->SetId("field");
        root->AddChild(std::move(field));
        auto other = std::make_unique<FloatField>();
        OtherField = other.get();
        other->SetId("other");
        root->AddChild(std::move(other));

        Ui = std::make_unique<UIManager>(Dev);
        Ui->SetRoot(std::move(root));

        const auto css = std::filesystem::temp_directory_path() / "ui_textfield_overflow_clip.css";
        {
            std::ofstream f(css);
            f << "#root { display: flex; flex-direction: row; width: 300px; height: 60px; }\n"
                 "#field, #other { width: " << fieldWidthPx << "px; height: 24px; font-size: 14px; }\n"
                 ".field-editor { width: 100%; height: 100%; padding: 0 4px; "
                 "border-width: 2px; border-color: #808080; }\n";
        }
        if (!Ui->AttachStyleFromFile(css.string()))
            return false;

        Field->SetValue(value);
        Rg = std::make_unique<UiRgHarness>(Dev);

        // Settle: first frames run layout solves + the full primitive regen.
        for (int i = 0; i < 3; ++i)
            Pump();

        Input = FindFirstTextInput(Field);
        return Input != nullptr;
    }

    void Pump()
    {
        Ui->Update(0.016f, /*interactive=*/true);
        DriveUiRender(*Ui, *Rg);
    }

    void Click(float x, float y)
    {
        Ui->OnMouseMove(x, y);
        Ui->OnMouseButton(0, true);
        Pump();
        Ui->OnMouseButton(0, false);
        Pump();
    }

    // Focus the field: its editing text replaces the display text one frame after the click.
    void FocusField()
    {
        Click(Field->GetLayoutX() + Field->GetLayoutWidth() * 0.5f, Field->GetLayoutY() + Field->GetLayoutHeight() * 0.5f);
        Pump();
    }

    // All primitives currently baked for the inner TextInput.
    std::vector<UI::UIPrimitive> InputPrims() const
    {
        std::vector<UI::UIPrimitive> prims;
        for (uint16_t i = 0;; ++i)
        {
            const UI::UIPrimitive* p = Ui->PeekPrimitiveForTesting(*Input, i);
            if (!p)
                break;
            prims.push_back(*p);
        }
        return prims;
    }

    ~FieldFixture()
    {
        Rg.reset();
        Ui.reset();
    }
};

// The editing text of this value is wider than the 28 px text box of a 40 px
// field: at rest the field shows a shorter display text, focused it shows all digits.
constexpr float kOverflowingValue = 7.665336f;
constexpr const char* kEditingText = "7.665336";

} // namespace

TEST(FloatFieldFormattingTests, FixedDecimalPlacesPreserveTrailingZeros)
{
    InspectableFloatField field;
    field.SetFixedDecimalPlaces(2);

    field.SetValue(0.0f);
    EXPECT_EQ(field.EditorText(), "0.00");
    field.SetValue(1.0f);
    EXPECT_EQ(field.EditorText(), "1.00");
    field.SetValue(-0.126f);
    EXPECT_EQ(field.EditorText(), "-0.13");
}

TEST(TextFieldOverflowClipTests, OverflowingValueClipsGlyphsToInputBox)
{
    FieldFixture fx;
    const bool inited = fx.Init(kOverflowingValue);
    if (!fx.Dev)
        GTEST_SKIP() << "Device init failed";
    ASSERT_TRUE(inited);
    if (!fx.Ui->GetDefaultFontAtlas())
        GTEST_SKIP() << "Font atlas not available";

    EXPECT_NE(fx.Input->GetValue(), kEditingText) << "at rest the field shows a text that fits its box";
    EXPECT_EQ(UIRenderCacheAccess::Cache(*fx.Input).ClipSlotIndex, UI::kNoClip)
        << "the display text at rest fits its box and costs no clip slot";

    fx.FocusField();
    ASSERT_EQ(fx.Input->GetValue(), kEditingText);
    const auto prims = fx.InputPrims();
    size_t glyphCount = 0;
    const RenderCache& inputCache = UIRenderCacheAccess::Cache(*fx.Input);
    for (const auto& p : prims)
    {
        if (UI::GetMode(p.ModeAndFlags) != UI::PrimitiveMode::Slug)
            continue;
        ++glyphCount;
        EXPECT_NE(inputCache.ClipSlotIndex, UI::kNoClip)
            << "overflowing text must allocate the element's clip slot";
        EXPECT_EQ(UI::GetClipIndex(p.ModeAndFlags), inputCache.ClipSlotIndex)
            << "every glyph must wear the self clip";
    }
    ASSERT_GT(glyphCount, 0u);

    // The mask is the TextInput's padding box (physical px == logical at
    // content scale 1): the editor's 2px border is excluded, so scrolled-out
    // glyph fragments can never paint over it.
    const UI::UIClipRect* cr = fx.Ui->PeekClipRectForTesting(inputCache.ClipSlotIndex);
    ASSERT_NE(cr, nullptr);
    constexpr float kBorderPx = 2.0f;
    EXPECT_NEAR(cr->Rect[0], fx.Input->GetLayoutX() + kBorderPx, 0.6f);
    EXPECT_NEAR(cr->Rect[2], fx.Input->GetLayoutWidth() - 2.0f * kBorderPx, 0.6f);
    EXPECT_LE(cr->Rect[0] + cr->Rect[2],
              fx.Field->GetLayoutX() + fx.Field->GetLayoutWidth() + 0.6f)
        << "clip must not extend past the field";

    // The number fields' fit takes its room from RestingTextRoom: from where the text starts (the content box's left
    // edge) to the right edge of this mask.
    const Box4& padding = fx.Input->GetLayoutPadding();
    const Box4& border = fx.Input->GetResolvedStyle().Layout.BorderWidth;
    const float textStart = fx.Input->GetLayoutX() + padding.Left + border.Left;
    EXPECT_NEAR(cr->Rect[0] + cr->Rect[2] - textStart,
                RestingTextRoom(fx.Input->GetLayoutX(), fx.Input->GetLayoutWidth(), padding, border, 1.0f), 0.01f)
        << "the fit's room and the renderer's mask differ";
}

TEST(TextFieldOverflowClipTests, FittingValueAllocatesNoClipSlot)
{
    FieldFixture fx;
    const bool inited = fx.Init(5.0f);
    if (!fx.Dev)
        GTEST_SKIP() << "Device init failed";
    ASSERT_TRUE(inited);
    if (!fx.Ui->GetDefaultFontAtlas())
        GTEST_SKIP() << "Font atlas not available";

    EXPECT_EQ(UIRenderCacheAccess::Cache(*fx.Input).ClipSlotIndex, UI::kNoClip)
        << "fitting text must not spend a clip slot";

    size_t glyphCount = 0;
    for (const auto& p : fx.InputPrims())
    {
        if (UI::GetMode(p.ModeAndFlags) != UI::PrimitiveMode::Slug)
            continue;
        ++glyphCount;
        EXPECT_EQ(UI::GetClipIndex(p.ModeAndFlags), UI::kNoClip)
            << "fitting glyphs keep the ambient clip";
    }
    ASSERT_GT(glyphCount, 0u);
}

TEST(TextFieldOverflowClipTests, DrainPreservesSelfClipOnGlyphs)
{
    FieldFixture fx;
    const bool inited = fx.Init(kOverflowingValue);
    if (!fx.Dev)
        GTEST_SKIP() << "Device init failed";
    ASSERT_TRUE(inited);
    if (!fx.Ui->GetDefaultFontAtlas())
        GTEST_SKIP() << "Font atlas not available";
    fx.FocusField();
    const RenderCache& inputCache = UIRenderCacheAccess::Cache(*fx.Input);
    ASSERT_NE(inputCache.ClipSlotIndex, UI::kNoClip);

    // Visual-only drains re-emit the element without a clip stack; the
    // preserved-ambient patch must not clobber the glyphs' self clip, and
    // ambient primitives (caret) must stay on the ambient index (kNoClip in
    // this tree — no overflow:hidden ancestors).
    for (int drain = 1; drain <= 2; ++drain)
    {
        fx.Input->MarkDirty(UIElement::VisualDirty);
        fx.Pump();

        size_t glyphCount = 0;
        for (const auto& p : fx.InputPrims())
        {
            const bool isGlyph = UI::GetMode(p.ModeAndFlags) == UI::PrimitiveMode::Slug;
            if (isGlyph)
                ++glyphCount;
            const uint16_t expected = isGlyph ? inputCache.ClipSlotIndex : UI::kNoClip;
            EXPECT_EQ(UI::GetClipIndex(p.ModeAndFlags), expected)
                << "after drain " << drain << (isGlyph ? " (glyph)" : " (overlay)");
        }
        ASSERT_GT(glyphCount, 0u) << "after drain " << drain;
    }
}

// Display shows Unity-width 7 significant digits; focus swaps to the full
// round-trip representation for editing and blur restores the display form,
// with the stored value bit-exact throughout.
TEST(TextFieldOverflowClipTests, DisplayPrecisionSwapsToFullWhileEditing)
{
    FieldFixture fx;
    constexpr float kWholeDisplayFieldPx = 96.0f;
    const bool inited = fx.Init(203.123456f, kWholeDisplayFieldPx);
    if (!fx.Dev)
        GTEST_SKIP() << "Device init failed";
    ASSERT_TRUE(inited);
    if (!fx.Ui->GetDefaultFontAtlas())
        GTEST_SKIP() << "Font atlas not available";

    const float stored = fx.Field->GetValue();
    EXPECT_EQ(fx.Input->GetValue(), "203.1235") << "display: 7 significant digits";

    // Focus: the full round-trip representation appears for editing. Focus
    // events settle one frame after the click (select-on-up deferral).
    fx.FocusField();
    EXPECT_EQ(fx.Input->GetValue(), "203.12346") << "editing: shortest exact round-trip";

    // Blur without editing: display form returns, stored value untouched.
    fx.Click(fx.OtherField->GetLayoutX() + fx.OtherField->GetLayoutWidth() * 0.5f,
             fx.OtherField->GetLayoutY() + fx.OtherField->GetLayoutHeight() * 0.5f);
    fx.Pump();
    EXPECT_EQ(fx.Input->GetValue(), "203.1235");
    EXPECT_EQ(fx.Field->GetValue(), stored) << "stored value is bit-exact";
}

// A self-clip written during a drain must intersect with (and stay parented
// to) the ambient ancestor clip. Regresses two drain bugs: the non-forked
// emit path not seeding the ambient, and the ambient being inferred from
// baked primitives instead of the emit-time stamp.
TEST(TextFieldOverflowClipTests, DrainInsideClippedContainerKeepsParentIntersection)
{
    auto* dev = SharedHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        auto wrap = std::make_unique<UIElement>();
        UIElement* wrapPtr = wrap.get();
        wrap->SetId("wrap");
        auto field = std::make_unique<FloatField>();
        FloatField* fieldPtr = field.get();
        field->SetId("field");
        wrap->AddChild(std::move(field));
        auto label = std::make_unique<Label>();
        Label* labelPtr = label.get();
        label->SetId("lbl");
        label->SetText("wwwwwwwwwwwwwwwwwwww");
        wrap->AddChild(std::move(label));
        root->AddChild(std::move(wrap));

        auto ui = std::make_unique<UIManager>(dev);
        ui->SetRoot(std::move(root));

        const auto css = std::filesystem::temp_directory_path() / "ui_overflow_clip_nested.css";
        {
            std::ofstream f(css);
            f << "#root { display: flex; width: 300px; height: 80px; }\n"
                 "#wrap { display: flex; flex-direction: row; width: 120px; height: 40px; "
                 "overflow: hidden; }\n"
                 "#field { width: 40px; height: 24px; font-size: 14px; }\n"
                 "#lbl { width: 40px; height: 24px; font-size: 14px; overflow: hidden; "
                 "white-space: nowrap; }\n"
                 ".field-editor { width: 100%; height: 100%; padding: 0 4px; }\n";
        }
        ASSERT_TRUE(ui->AttachStyleFromFile(css.string()));
        fieldPtr->SetValue(kOverflowingValue);

        UiRgHarness rg(dev);
        auto pump = [&]() {
            ui->Update(0.016f, /*interactive=*/true);
            DriveUiRender(*ui, rg);
        };
        for (int i = 0; i < 3; ++i)
            pump();
        if (!ui->GetDefaultFontAtlas())
            GTEST_SKIP() << "Font atlas not available";

        // Focus the field, so its editing text is wider than its box and takes the self-clip.
        ui->OnMouseMove(fieldPtr->GetLayoutX() + fieldPtr->GetLayoutWidth() * 0.5f,
                        fieldPtr->GetLayoutY() + fieldPtr->GetLayoutHeight() * 0.5f);
        ui->OnMouseButton(0, true);
        pump();
        ui->OnMouseButton(0, false);
        pump();
        pump();

        TextInput* input = FindFirstTextInput(fieldPtr);
        ASSERT_NE(input, nullptr);
        ASSERT_NE(UIRenderCacheAccess::Cache(*wrapPtr).ClipSlotIndex, UI::kNoClip) << "container owns the children clip";
        ASSERT_NE(UIRenderCacheAccess::Cache(*input).ClipSlotIndex, UI::kNoClip);
        ASSERT_NE(UIRenderCacheAccess::Cache(*labelPtr).ClipSlotIndex, UI::kNoClip);

        auto checkParent = [&](const UIElement* el, const char* what, int drain) {
            const UI::UIClipRect* cr = ui->PeekClipRectForTesting(UIRenderCacheAccess::Cache(*el).ClipSlotIndex);
            ASSERT_NE(cr, nullptr);
            EXPECT_EQ(cr->ParentIndex, UIRenderCacheAccess::Cache(*wrapPtr).ClipSlotIndex)
                << what << " must stay parented to the container clip (drain " << drain << ")";
            const UI::UIClipRect* wrapCr = ui->PeekClipRectForTesting(UIRenderCacheAccess::Cache(*wrapPtr).ClipSlotIndex);
            ASSERT_NE(wrapCr, nullptr);
            EXPECT_LE(cr->Rect[0] + cr->Rect[2], wrapCr->Rect[0] + wrapCr->Rect[2] + 0.6f)
                << what << " mask must stay intersected with the container (drain " << drain << ")";
        };
        checkParent(input, "input", 0);
        checkParent(labelPtr, "label", 0);

        // TextInput drains re-emit inline (UiThreadOnly); the Label drains
        // through the non-forked emit slice — both must keep the parentage.
        for (int drain = 1; drain <= 2; ++drain)
        {
            input->MarkDirty(UIElement::VisualDirty);
            labelPtr->MarkDirty(UIElement::VisualDirty);
            pump();
            checkParent(input, "input", drain);
            checkParent(labelPtr, "label", drain);
        }
    }
}

// A committed edit and a refresh of the value between two layout passes show every digit that fits the laid-out
// box, the same text a layout pass shows, not the suffix form.
TEST(TextFieldOverflowClipTests, ACommitAndARefreshShowTheDigitsThatFit)
{
    auto* dev = SharedHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        auto field = std::make_unique<DoubleField>();
        DoubleField* fieldPtr = field.get();
        field->SetId("field");
        root->AddChild(std::move(field));
        auto other = std::make_unique<DoubleField>();
        DoubleField* otherPtr = other.get();
        other->SetId("other");
        root->AddChild(std::move(other));

        auto ui = std::make_unique<UIManager>(dev);
        ui->SetRoot(std::move(root));
        const auto css = std::filesystem::temp_directory_path() / "ui_real_field_commit_display.css";
        {
            std::ofstream f(css);
            f << "#root { display: flex; flex-direction: row; width: 600px; height: 60px; }\n"
                 "#field, #other { width: 200px; height: 24px; font-size: 14px; }\n"
                 ".field-editor { width: 100%; height: 100%; padding: 0 4px; }\n";
        }
        ASSERT_TRUE(ui->AttachStyleFromFile(css.string()));
        fieldPtr->SetValue(300001.0635854117);

        UiRgHarness rg(dev);
        auto pump = [&]() {
            ui->Update(0.016f, /*interactive=*/true);
            DriveUiRender(*ui, rg);
        };
        for (int i = 0; i < 3; ++i)
            pump();
        if (!ui->GetDefaultFontAtlas())
            GTEST_SKIP() << "Font atlas not available";
        TextInput* input = FindFirstTextInput(fieldPtr);
        ASSERT_NE(input, nullptr);
        ASSERT_EQ(input->GetValue(), "300 001.063585") << "the laid-out display before the edit";

        // Type a value and commit it with Enter, then move the focus away.
        fieldPtr->OnFocusChanged(true);
        input->SelectAll();
        for (const char c : std::string("300123.4567"))
            input->OnChar(static_cast<unsigned int>(c));
        input->OnKey(Input::kKeyCode_Enter, 0, nullptr);
        fieldPtr->OnFocusChanged(false);
        pump();
        EXPECT_EQ(fieldPtr->GetValue(), 300123.4567);
        EXPECT_EQ(input->GetValue(), "300 123.4567") << "the committed display";

        // A host refreshes the value without an edit.
        otherPtr->SetValueWithoutNotify(-299002.43639519654);
        pump();
        TextInput* otherInput = FindFirstTextInput(otherPtr);
        ASSERT_NE(otherInput, nullptr);
        EXPECT_EQ(otherInput->GetValue(), "-299 002.436395") << "the refreshed display";
    }
}

TEST(TextFieldOverflowClipTests, FocusedOverflowScrollsToCaretAndResetsOnBlur)
{
    FieldFixture fx;
    const bool inited = fx.Init(kOverflowingValue);
    if (!fx.Dev)
        GTEST_SKIP() << "Device init failed";
    ASSERT_TRUE(inited);
    if (!fx.Ui->GetDefaultFontAtlas())
        GTEST_SKIP() << "Font atlas not available";

    EXPECT_FLOAT_EQ(fx.Input->GetTextScrollX(), 0.0f) << "unfocused fields never scroll";

    // Focus the field: focus-gain selects all, placing the caret at the end
    // of the overflowing value, so the render pass must scroll it into view.
    fx.Click(fx.Field->GetLayoutX() + fx.Field->GetLayoutWidth() * 0.5f,
             fx.Field->GetLayoutY() + fx.Field->GetLayoutHeight() * 0.5f);
    fx.Input->SelectAll(); // caret to end regardless of click-caret placement
    fx.Input->MarkDirty(UIElement::VisualDirty);
    fx.Pump();
    EXPECT_GT(fx.Input->GetTextScrollX(), 0.0f)
        << "caret at the end of overflowing text must scroll into view";

    // Blur (focus the second field): the value snaps back to its start.
    fx.Click(fx.OtherField->GetLayoutX() + fx.OtherField->GetLayoutWidth() * 0.5f,
             fx.OtherField->GetLayoutY() + fx.OtherField->GetLayoutHeight() * 0.5f);
    fx.Pump();
    EXPECT_FLOAT_EQ(fx.Input->GetTextScrollX(), 0.0f) << "blur resets the scroll";
}
