// Bidirectional and RTL UI label layout through the real UIManager pipeline.
//
// Mixed-script labels whose first strong letter is LTR (Greek, Cyrillic) must
// shape LTR with positive pen positions inside their content box rather than
// spilling left over sibling controls. Pure RTL labels must stay inside their
// content box from the right (RTL start) edge, with overflow clip and ellipsis
// seeing the same horizontal extent the glyphs occupy.

#include "RobotoTestFont.h"
#include "UIRgTestHarness.h"

#include "../Source/TextShapeCache.h"

#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"
#include "UI/Controls/Label.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

struct BidiLabelFixture
{
    // First member: destroyed last, after this fixture's UIManager releases its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    IDevice* Dev = nullptr;
    std::unique_ptr<UIManager> Ui;
    std::unique_ptr<UiRgHarness> Rg;
    Label* Lbl = nullptr;
    std::filesystem::path CssPath;

    bool Init(const std::string& text, float labelWidthPx, const char* extraCss = "",
              const char* overrideFontFile = nullptr)
    {
        Dev = SharedHeadlessDevice();
        if (!Dev)
            return false;

        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        auto icon = std::make_unique<UIElement>();
        icon->SetId("icon");
        root->AddChild(std::move(icon));
        auto label = std::make_unique<Label>();
        Lbl = label.get();
        Lbl->SetId("lbl");
        root->AddChild(std::move(label));

        Ui = std::make_unique<UIManager>(Dev);
        if (overrideFontFile)
        {
            const std::vector<uint8_t> fontBytes = UITesting::LoadStagedFontBytes(overrideFontFile);
            if (fontBytes.empty())
                return false;
            if (!Ui->SetDefaultFontBytes(fontBytes))
                return false;
        }
        Ui->SetRoot(std::move(root));

        CssPath = std::filesystem::temp_directory_path() /
                  ("ui_text_bidi_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".css");
        {
            std::ofstream f(CssPath);
            f << "#root { display: flex; flex-direction: row; width: 400px; height: 60px; }\n"
              << "#icon { width: 60px; height: 24px; }\n"
              << "#lbl { width: " << labelWidthPx << "px; height: 24px; font-size: 16px; "
              << "white-space: nowrap; overflow: hidden; }\n"
              << extraCss << "\n";
        }
        if (!Ui->AttachStyleFromFile(CssPath.string()))
            return false;

        Lbl->SetText(text);
        Rg = std::make_unique<UiRgHarness>(Dev);
        for (int i = 0; i < 4; ++i)
            Pump();
        return true;
    }

    void Pump()
    {
        Ui->Update(0.016f, /*interactive=*/true);
        DriveUiRender(*Ui, *Rg);
    }

    std::vector<UI::UIPrimitive> GlyphPrims() const
    {
        std::vector<UI::UIPrimitive> out;
        for (uint16_t i = 0;; ++i)
        {
            const UI::UIPrimitive* p = Ui->PeekPrimitiveForTesting(*Lbl, i);
            if (!p)
                break;
            if (UI::GetMode(p->ModeAndFlags) == UI::PrimitiveMode::Slug)
                out.push_back(*p);
        }
        return out;
    }

    float ContentLeft() const
    {
        const ResolvedStyle& rs = Lbl->GetResolvedStyle();
        return Lbl->GetLayoutX() + rs.Layout.Padding.Left + rs.Layout.BorderWidth.Left;
    }

    float ContentRight() const
    {
        const ResolvedStyle& rs = Lbl->GetResolvedStyle();
        return Lbl->GetLayoutX() + Lbl->GetLayoutWidth() -
               rs.Layout.Padding.Right - rs.Layout.BorderWidth.Right;
    }

    ~BidiLabelFixture()
    {
        Rg.reset();
        Ui.reset();
        if (!CssPath.empty())
        {
            std::error_code ec;
            std::filesystem::remove(CssPath, ec);
        }
    }
};

} // namespace

TEST(TextBidiLayoutTests, MixedGreekAndHebrewLabelDrawsInsideContentBoxInLtrOrder)
{
    // Issue #9351 repro: "Ωδ-אב" beside an icon must draw LTR inside its own box.
    const char* kCases[] = {
        "\xCE\xA9\xCE\xB4-\xD7\x90\xD7\x91",       // Ωδ-אב
        "\xCE\xA9\xD7\x90.scene",                  // Ωא.scene
        "\xD0\x94\xD0\xB1-\xD7\x90\xD7\x91",       // Дб-אב
    };

    for (const char* text : kCases)
    {
        SCOPED_TRACE(text);
        BidiLabelFixture fx;
        if (!fx.Init(text, 220.0f))
            GTEST_SKIP() << "Device init failed";
        if (!fx.Ui->GetDefaultFontAtlas())
            GTEST_SKIP() << "Font atlas not available";

        const float left = fx.ContentLeft();
        const float right = fx.ContentRight();
        ASSERT_NEAR(left, 60.0f, 0.5f) << "label sits to the right of the 60px icon";

        const auto glyphs = fx.GlyphPrims();
        ASSERT_GE(glyphs.size(), 3u);

        for (size_t i = 0; i < glyphs.size(); ++i)
        {
            EXPECT_GE(glyphs[i].X, left - 1.0f) << "glyph " << i << " must not spill left over the icon";
            EXPECT_LE(glyphs[i].X + glyphs[i].W, right + 1.0f) << "glyph " << i << " must fit inside the box";
            if (i > 0)
                EXPECT_GT(glyphs[i].X, glyphs[i - 1].X) << "glyphs must advance left to right";
        }
        EXPECT_NEAR(glyphs.front().X, left, 4.0f) << "LTR label must start at its content box left edge";
    }
}

TEST(TextBidiLayoutTests, LabelDrawsABoxForEachLetterItsFontLacks)
{
    // Roboto has no Hebrew letter. Each one draws the missing-glyph box, so a name of
    // such letters is not an empty row, and a mixed name shows that letters are there.
    struct Case
    {
        const char* Text;
        size_t Glyphs;
    };
    const Case kCases[] = {
        {"\xCE\xA9\xCE\xB4-\xD7\x90\xD7\x91", 5u}, // Ωδ-אב: three glyphs and two boxes
        {"\xD7\x90\xD7\x91\xD7\x92\xD7\x93", 4u},  // אבגד: four boxes and no known letter
        {"\xCE\xA9\xE2\x80\x8D\xCE\xB4", 2u},      // Ω, zero width joiner, δ: the joiner draws nothing
    };

    for (const Case& c : kCases)
    {
        SCOPED_TRACE(c.Text);
        BidiLabelFixture fx;
        if (!fx.Init(c.Text, 220.0f))
            GTEST_SKIP() << "Device init failed";
        if (!fx.Ui->GetDefaultFontAtlas())
            GTEST_SKIP() << "Font atlas not available";

        const auto glyphs = fx.GlyphPrims();
        EXPECT_EQ(glyphs.size(), c.Glyphs);
        EXPECT_GT(fx.Lbl->GetOrCreateTextShapeCache().TotalWidth, 0.0f);
        for (size_t i = 0; i < glyphs.size(); ++i)
        {
            EXPECT_GE(glyphs[i].X, fx.ContentLeft() - 1.0f) << "glyph " << i;
            EXPECT_LE(glyphs[i].X + glyphs[i].W, fx.ContentRight() + 1.0f) << "glyph " << i;
            EXPECT_GT(glyphs[i].W, 1.0f) << "glyph " << i;
        }
    }
}

TEST(TextBidiLayoutTests, PureRtlLabelDrawsInsideContentBoxFromRightStartEdge)
{
    const char* kArabic = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7"; // مرحبا
    BidiLabelFixture fx;
    if (!fx.Init(kArabic, 240.0f, "", "NotoSansArabic-Regular.ttf"))
        GTEST_SKIP() << "Device or Arabic test font not available";

    const float left = fx.ContentLeft();
    const float right = fx.ContentRight();
    ASSERT_NEAR(left, 60.0f, 0.5f);
    ASSERT_NEAR(right, 300.0f, 0.5f);

    const auto glyphs = fx.GlyphPrims();
    ASSERT_GT(glyphs.size(), 0u);

    float minX = std::numeric_limits<float>::infinity();
    float maxRight = -std::numeric_limits<float>::infinity();
    for (size_t i = 0; i < glyphs.size(); ++i)
    {
        minX = std::min(minX, glyphs[i].X);
        maxRight = std::max(maxRight, glyphs[i].X + glyphs[i].W);
        EXPECT_GE(glyphs[i].X, left - 1.0f) << "RTL glyph " << i << " must not spill left of content box";
        EXPECT_LE(glyphs[i].X + glyphs[i].W, right + 1.0f) << "RTL glyph " << i << " must stay inside content box";
    }
    EXPECT_GT(minX, left + 100.0f) << "default-aligned RTL label must anchor to the right start edge";
    EXPECT_NEAR(maxRight, right, 6.0f) << "RTL run must start at the content box right edge";

    // Explicit text-align: left keeps physical left alignment, still strictly inside the content box.
    BidiLabelFixture leftFx;
    if (!leftFx.Init(kArabic, 240.0f, "#lbl { text-align: left; }", "NotoSansArabic-Regular.ttf"))
        GTEST_SKIP() << "Device or Arabic test font not available";
    const auto leftGlyphs = leftFx.GlyphPrims();
    ASSERT_GT(leftGlyphs.size(), 0u);
    float leftMinX = std::numeric_limits<float>::infinity();
    for (size_t i = 0; i < leftGlyphs.size(); ++i)
    {
        leftMinX = std::min(leftMinX, leftGlyphs[i].X);
        EXPECT_GE(leftGlyphs[i].X, leftFx.ContentLeft() - 1.0f);
        EXPECT_LE(leftGlyphs[i].X + leftGlyphs[i].W, leftFx.ContentRight() + 1.0f);
    }
    EXPECT_NEAR(leftMinX, leftFx.ContentLeft(), 6.0f);

    // Wrapped multiline RTL label aligns every wrapped line inside the content box from the right edge.
    const char* kWrappedArabic =
        "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD8\xA8\xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85 "
        "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7";
    BidiLabelFixture wrapFx;
    if (!wrapFx.Init(kWrappedArabic, 100.0f, "#lbl { height: 60px; white-space: normal; }",
                     "NotoSansArabic-Regular.ttf"))
        GTEST_SKIP() << "Device or Arabic test font not available";
    const auto wrapGlyphs = wrapFx.GlyphPrims();
    ASSERT_GT(wrapGlyphs.size(), 0u);
    ASSERT_GE(wrapFx.Lbl->GetOrCreateTextShapeCache().Lines.size(), 2u);
    for (size_t i = 0; i < wrapGlyphs.size(); ++i)
    {
        EXPECT_GE(wrapGlyphs[i].X, wrapFx.ContentLeft() - 1.0f);
        EXPECT_LE(wrapGlyphs[i].X + wrapGlyphs[i].W, wrapFx.ContentRight() + 1.0f);
    }
}

TEST(TextBidiLayoutTests, OverflowingRtlLabelClipsAndEllipsizesWithinContentBox)
{
    const char* kLongArabic =
        "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD8\xA8\xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85 "
        "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD8\xA8\xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85";

    {
        BidiLabelFixture clipFx;
        if (!clipFx.Init(kLongArabic, 80.0f, "#lbl { text-overflow: clip; }", "NotoSansArabic-Regular.ttf"))
            GTEST_SKIP() << "Device or Arabic test font not available";

        const auto glyphs = clipFx.GlyphPrims();
        ASSERT_GT(glyphs.size(), 0u);

        const float right = clipFx.ContentRight();
        float maxRight = -std::numeric_limits<float>::infinity();
        for (const auto& g : glyphs)
        {
            maxRight = std::max(maxRight, g.X + g.W);
            EXPECT_NE(UI::GetClipIndex(g.ModeAndFlags), UI::kNoClip)
                << "overflowing RTL run must trigger own-text overflow clipping";
        }
        EXPECT_NEAR(maxRight, right, 6.0f) << "clipped RTL run must start from the content box right edge";
        EXPECT_TRUE(clipFx.Lbl->GetOrCreateTextShapeCache().LastRunCut.load(std::memory_order_relaxed));
    }

    {
        BidiLabelFixture ellFx;
        if (!ellFx.Init(kLongArabic, 80.0f, "#lbl { text-overflow: ellipsis; }", "NotoSansArabic-Regular.ttf"))
            GTEST_SKIP() << "Device or Arabic test font not available";

        const float left = ellFx.ContentLeft();
        const float right = ellFx.ContentRight();
        const auto glyphs = ellFx.GlyphPrims();
        ASSERT_GT(glyphs.size(), 0u);
        EXPECT_TRUE(ellFx.Lbl->WasLastRunEllipsized());
        for (size_t i = 0; i < glyphs.size(); ++i)
        {
            EXPECT_GE(glyphs[i].X, left - 1.0f) << "ellipsized RTL glyph " << i << " must stay inside left edge";
            EXPECT_LE(glyphs[i].X + glyphs[i].W, right + 1.0f)
                << "ellipsized RTL glyph " << i << " must stay inside right edge";
        }
    }
}

TEST(TextBidiLayoutTests, RtlEllipsisCaretMappingStaysMonotonicOverEllipsis)
{
    // Synthetic RTL visual line of width 200 cut into an 80px box with a 12px ellipsis:
    // kept tail glyphs start at x=137 (room=68, 200-137=63 <= 68), TailShiftX=-120,
    // EllipsisPenX = 137 - 120 - 12 = 5 (> 0) with HeadEnd == 0.
    using GP = Rendering::Text::FontAtlas::GlyphPlacement;
    std::vector<GP> glyphs(20);
    for (size_t i = 0; i < glyphs.size(); ++i)
    {
        glyphs[i].x = static_cast<float>(i) * 10.0f + 7.0f;
        glyphs[i].width = 8.0f;
    }

    const EllipsisCut cut = CutEndForRtlEllipsis(glyphs, 200.0f, 80.0f, 12.0f);
    ASSERT_TRUE(cut.IsStartCut);
    ASSERT_EQ(cut.HeadEnd, 0u);
    ASSERT_GT(cut.EllipsisPenX, 0.0f);
    ASSERT_LT(cut.TailBegin, glyphs.size());

    std::array<float, 6> carets = {0.0f, 2.0f, 50.0f, cut.TailPenX, 170.0f, 200.0f};
    MapCaretsThroughEllipsisCut(cut, carets);

    EXPECT_NEAR(carets[0], cut.EllipsisPenX, 1e-4f);
    EXPECT_GT(carets[1], carets[0]);
    EXPECT_LT(carets[1], cut.EllipsisPenX + cut.EllipsisWidth);
    EXPECT_GT(carets[2], carets[1]);
    EXPECT_LT(carets[2], cut.EllipsisPenX + cut.EllipsisWidth);
    EXPECT_NEAR(carets[3], cut.EllipsisPenX + cut.EllipsisWidth, 1e-4f);
    EXPECT_NEAR(carets[4], 170.0f + cut.TailShiftX, 1e-4f);
    EXPECT_NEAR(carets[5], 80.0f, 1e-4f);
    for (size_t i = 1; i < carets.size(); ++i)
        EXPECT_GE(carets[i], carets[i - 1] - 1e-4f);
}

TEST(TextBidiLayoutTests, InheritedTextAlignIsNotClobberedOnRtlLabel)
{
    const char* kArabic = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7"; // مرحبا

    // 1) Ancestor sets text-align: center; RTL child omits text-align -> must stay centered, not forced right.
    {
        BidiLabelFixture fx;
        if (!fx.Init(kArabic, 240.0f, "#root { text-align: center; }", "NotoSansArabic-Regular.ttf"))
            GTEST_SKIP() << "Device or Arabic test font not available";

        const float left = fx.ContentLeft();
        const float right = fx.ContentRight();
        const auto glyphs = fx.GlyphPrims();
        ASSERT_GT(glyphs.size(), 0u);

        float minX = std::numeric_limits<float>::infinity();
        float maxRight = -std::numeric_limits<float>::infinity();
        for (const auto& g : glyphs)
        {
            minX = std::min(minX, g.X);
            maxRight = std::max(maxRight, g.X + g.W);
            EXPECT_GE(g.X, left - 1.0f);
            EXPECT_LE(g.X + g.W, right + 1.0f);
        }
        const float glyphCenter = (minX + maxRight) * 0.5f;
        const float boxCenter = (left + right) * 0.5f;
        EXPECT_NEAR(glyphCenter, boxCenter, 6.0f)
            << "RTL label must inherit ancestor text-align: center instead of being forced right";
    }

    // 2) Ancestor sets text-align: left; RTL child omits text-align -> must stay left-aligned.
    {
        BidiLabelFixture fx;
        if (!fx.Init(kArabic, 240.0f, "#root { text-align: left; }", "NotoSansArabic-Regular.ttf"))
            GTEST_SKIP() << "Device or Arabic test font not available";

        const auto glyphs = fx.GlyphPrims();
        ASSERT_GT(glyphs.size(), 0u);
        float minX = std::numeric_limits<float>::infinity();
        for (const auto& g : glyphs)
            minX = std::min(minX, g.X);
        EXPECT_NEAR(minX, fx.ContentLeft(), 6.0f)
            << "RTL label must inherit ancestor text-align: left instead of being forced right";
    }
}

TEST(TextBidiLayoutTests, WarmMixedBidiLabelSteadyLayoutAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    // 15-byte mixed Arabic + Latin label (within SSO so Label::GetTextMeasureData's
    // value-return copy does not mask BiDi/shaping allocations during Yoga relayout).
    const std::string kLabelMixed = "a \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 18";
    // Long mixed Arabic + Latin + explicit isolate string for uncached ShapeText / BiDi X10.
    const std::string kLongBidi =
        "a\xE2\x81\xA7\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7\xE2\x81\xA9 18 \xD8\xA8\xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85!";

    BidiLabelFixture fx;
    if (!fx.Init(kLabelMixed, 240.0f, "", "NotoSansArabic-Regular.ttf"))
        GTEST_SKIP() << "Device or Arabic test font not available";

    auto* atlas = fx.Ui->GetDefaultFontAtlas();
    ASSERT_NE(atlas, nullptr);

    // Warm FontAtlas BiDi X10 + shaping scratch buffers and Slug atlas pages.
    Rendering::Text::FontAtlas::ShapeResult shaped;
    atlas->ShapeText(kLongBidi, 16.0f, shaped);
    (void)atlas->MeasureUtf8(kLongBidi, 16.0f);
    // Warm UIManager layout/update path on the mixed RTL+LTR label.
    fx.Lbl->MarkDirty(UIElement::LayoutDirty);
    fx.Ui->Update(0.016f, /*interactive=*/true);

    std::uint64_t shapeAllocs = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        atlas->ShapeText(kLongBidi, 16.0f, shaped);
        (void)atlas->MeasureUtf8(kLongBidi, 16.0f);
        shapeAllocs = scope.Count();
    }
    EXPECT_EQ(shapeAllocs, 0u) << "warm mixed-direction non-ASCII BiDi shaping allocated on the heap";

    std::uint64_t layoutAllocs = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        fx.Lbl->MarkDirty(UIElement::LayoutDirty);
        fx.Ui->Update(0.016f, /*interactive=*/true);
        layoutAllocs = scope.Count();
    }
    EXPECT_EQ(layoutAllocs, 0u) << "warm mixed-direction non-ASCII label relayout allocated on the heap";

    // Letters that the font lacks draw boxes; a warm relayout of them allocates nothing either.
    BidiLabelFixture boxFx;
    if (!boxFx.Init("\xCE\xA9\xCE\xB4-\xD7\x90\xD7\x91", 240.0f))
        GTEST_SKIP() << "Device init failed";
    ASSERT_EQ(boxFx.GlyphPrims().size(), 5u);
    std::uint64_t boxLayoutAllocs = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        boxFx.Lbl->MarkDirty(UIElement::LayoutDirty);
        boxFx.Ui->Update(0.016f, /*interactive=*/true);
        boxLayoutAllocs = scope.Count();
    }
    EXPECT_EQ(boxLayoutAllocs, 0u) << "warm relayout of a label with missing-glyph boxes allocated on the heap";
}
