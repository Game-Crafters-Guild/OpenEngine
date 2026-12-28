// A percent flex basis follows its container. An item with a percent basis takes its share of the container at
// every width: after the container widens or narrows, when the first layout is wide, inside a percent container, in
// a container that its own flex sizes, and in a container that one pass measures at one width and lays out at another.

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "Mathematics/Vector2.h"
#include "Rendering/Core/Device.h"
#include "UI/Layout/YogaLayout.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#if defined(GE_HAVE_YOGA) && GE_HAVE_YOGA
#include <yoga/Yoga.h>
#endif

using namespace GameEngine;

namespace
{

constexpr uint32_t kViewportHeight = 300;
constexpr float kTolerancePx = 0.5f;
constexpr float kFrameSeconds = 0.016f;
constexpr int kSettleFrames = 3;
// The fixed item beside a flexing container.
constexpr float kFixedItemPx = 100.0f;

// The sheet of every shape: a row across the window, items with a percent basis, a fixed item and fillers.
constexpr const char* kSheet = R"(
#root { display: flex; flex-direction: column; width: 100%; height: 100%; }
.row { display: flex; flex-direction: row; height: 20px; }
.window-row { width: 100%; }
.share-45 { flex: 0 0 45%; height: 20px; }
.share-50 { flex: 0 0 50%; height: 20px; }
.fill { flex: 1 1 0%; height: 20px; }
.fixed { flex: 0 0 100px; height: 20px; }
.flexed-zero-basis { flex: 1 1 0%; }
)";

UIElement* AddBox(UIElement* parent, const char* classes)
{
    auto box = std::make_unique<UIElement>();
    UIElement* raw = box.get();
    std::string list(classes);
    size_t start = 0;
    while (start < list.size())
    {
        const size_t end = list.find(' ', start);
        raw->AddClass(list.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    parent->AddChild(std::move(box));
    return raw;
}

// A UI over a root that holds one shape; `Probed` is the percent item whose width each test reads.
struct ShapeFixture
{
    std::unique_ptr<Rendering::IDevice> Device;
    std::unique_ptr<UIManager> Ui;
    UIElement* Row = nullptr;
    UIElement* Probed = nullptr;

    bool Init(UIElement* (*build)(UIElement* root, ShapeFixture& fixture))
    {
        Device = MakeHeadlessDevice();
        if (!Device)
            return false;
        UIRegistration::RegisterBuiltInControls();
        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        Probed = build(root.get(), *this);
        Ui = std::make_unique<UIManager>(Device.get());
        Ui->SetRoot(std::move(root));
        Stylesheet sheet{};
        EXPECT_TRUE(UIParsing::CSSParser::ParseStylesFromString(kSheet, sheet));
        Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
        return true;
    }

    void LayOutAt(uint32_t width)
    {
        Ui->SetLayoutSizeOverride(width, kViewportHeight);
        for (int i = 0; i < kSettleFrames; ++i)
            Ui->Update(kFrameSeconds, /*interactive=*/false);
    }
};

// A row across the window: a 45% item and a filler.
UIElement* BuildShareRow(UIElement* root, ShapeFixture& fixture)
{
    fixture.Row = AddBox(root, "row window-row");
    UIElement* share = AddBox(fixture.Row, "share-45");
    AddBox(fixture.Row, "fill");
    return share;
}

// A 50% item inside a 50% item of a row across the window: a quarter of the row.
UIElement* BuildNestedChain(UIElement* root, ShapeFixture& fixture)
{
    fixture.Row = AddBox(root, "row window-row");
    UIElement* outer = AddBox(fixture.Row, "row share-50");
    AddBox(fixture.Row, "fill");
    UIElement* inner = AddBox(outer, "share-50");
    AddBox(outer, "fill");
    return inner;
}

// A container that its own flex sizes (basis 0%) beside a 100 px item; a 50% item inside it.
UIElement* BuildFlexedZeroBasis(UIElement* root, ShapeFixture& fixture)
{
    fixture.Row = AddBox(root, "row window-row");
    UIElement* container = AddBox(fixture.Row, "row flexed-zero-basis");
    AddBox(fixture.Row, "fixed");
    UIElement* share = AddBox(container, "share-50");
    AddBox(container, "fill");
    return share;
}

// Lays the shape out at each width in turn, the first one being its first layout, and expects the probed item
// at `expected(row width)` each time.
template <size_t N>
void ExpectAtEveryWidth(UIElement* (*build)(UIElement*, ShapeFixture&), const std::array<uint32_t, N>& widths,
                        float (*expected)(float rowWidth))
{
    ShapeFixture fixture;
    if (!fixture.Init(build))
        GTEST_SKIP() << "no Vulkan device";
    for (size_t i = 0; i < widths.size(); ++i)
    {
        SCOPED_TRACE(testing::Message() << "layout " << i + 1 << " at " << widths[i] << " px");
        fixture.LayOutAt(widths[i]);
        const float row = fixture.Row->GetLayoutWidth();
        ASSERT_NEAR(row, static_cast<float>(widths[i]), kTolerancePx) << "the row does not span the window";
        EXPECT_NEAR(fixture.Probed->GetLayoutWidth(), expected(row), kTolerancePx)
            << "the percent item is " << fixture.Probed->GetLayoutWidth() << " px of a " << row << " px row";
    }
}

float FortyFivePercent(float row)
{
    return 0.45f * row;
}

float QuarterOfTheRow(float row)
{
    return 0.25f * row;
}

float HalfBesideTheFixedItem(float row)
{
    return 0.5f * (row - kFixedItemPx);
}

constexpr std::array<uint32_t, 5> kNarrowFirst{255, 600, 383, 255, 600};
constexpr std::array<uint32_t, 5> kWideFirst{600, 255, 383, 600, 255};

} // namespace

TEST(PercentFlexBasis, AnItemKeepsItsShareWhenItsContainerWidensAndNarrows)
{
    ExpectAtEveryWidth(BuildShareRow, kNarrowFirst, FortyFivePercent);
}

TEST(PercentFlexBasis, AnItemKeepsItsShareWhenTheFirstLayoutIsWide)
{
    ExpectAtEveryWidth(BuildShareRow, kWideFirst, FortyFivePercent);
}

TEST(PercentFlexBasis, APercentItemInsideAPercentItemFollowsTheRow)
{
    ExpectAtEveryWidth(BuildNestedChain, kNarrowFirst, QuarterOfTheRow);
}

TEST(PercentFlexBasis, AnItemFollowsAContainerThatItsOwnFlexSizes)
{
    ExpectAtEveryWidth(BuildFlexedZeroBasis, kNarrowFirst, HalfBesideTheFixedItem);
}

#if defined(GE_HAVE_YOGA) && GE_HAVE_YOGA

namespace
{

using UILayout::YogaAdapter;

// The styles here hold px and percent only, so no length reads the viewport.
const Mathematics::Vector2 kNoViewportUnits{};

// A measured leaf that stands for a text: a fixed size, and a count of the measure callbacks.
struct CountedLeaf
{
    int Calls = 0;
};

YGSize MeasureCountedLeaf(YGNodeConstRef node, float, YGMeasureMode, float, YGMeasureMode)
{
    static_cast<CountedLeaf*>(YGNodeGetContext(node))->Calls++;
    return YGSize{40.0f, 20.0f};
}

YGNodeRef AddFlexNode(YGNodeRef parent, float grow, float shrink, StyleLength basis)
{
    YGNodeRef node = YogaAdapter::CreateNode();
    ResolvedStyle style;
    style.Layout.DisplayMode = DisplayMode::Flex;
    style.Layout.FlexDirection = FlexDirection::Row;
    style.Layout.HasFlexDirection = true;
    style.Layout.FlexGrow = grow;
    style.Layout.FlexShrink = shrink;
    style.Layout.FlexBasis = basis;
    YogaAdapter::ApplyStyle(node, style, kNoViewportUnits);
    if (parent)
        YGNodeInsertChild(parent, node, YGNodeGetChildCount(parent));
    return node;
}

} // namespace

// The engine's Yoga config: a growing container (flex: 1 0 auto) beside a 100 px item holds a 50% item with a text
// leaf in it. One pass measures the container at the row's width and lays it out at the row less the fixed item.
// The 50% item takes half of the second width, also after a text change, which measures only the changed leaf once.
TEST(PercentFlexBasis, AnItemFollowsAContainerThatOnePassMeasuresAndThenFlexes)
{
    if (!YogaAdapter::IsAvailable())
        GTEST_SKIP() << "Yoga not available";

    YGNodeRef row = AddFlexNode(nullptr, 0.0f, 1.0f, StyleLength::Auto());
    YGNodeRef container = AddFlexNode(row, 1.0f, 0.0f, StyleLength::Auto());
    AddFlexNode(row, 0.0f, 0.0f, StyleLength::Px(kFixedItemPx));
    YGNodeRef share = AddFlexNode(container, 0.0f, 0.0f, StyleLength::Percent(50.0f));
    AddFlexNode(container, 1.0f, 1.0f, StyleLength::Percent(0.0f));
    YGNodeRef leaf = YogaAdapter::CreateNode();
    CountedLeaf counted;
    YGNodeSetContext(leaf, &counted);
    YGNodeSetMeasureFunc(leaf, &MeasureCountedLeaf);
    YGNodeInsertChild(share, leaf, 0);

    for (const float width : {255.0f, 600.0f, 383.0f})
    {
        SCOPED_TRACE(testing::Message() << "row at " << width << " px");
        YogaAdapter::CalculateLayout(row, width, static_cast<float>(kViewportHeight));
        EXPECT_NEAR(YGNodeLayoutGetWidth(share), HalfBesideTheFixedItem(width), kTolerancePx)
            << "the layout at this width";

        counted.Calls = 0;
        YogaAdapter::MarkDirtyAndPropagate(leaf);
        YogaAdapter::CalculateLayout(row, width, static_cast<float>(kViewportHeight));
        EXPECT_NEAR(YGNodeLayoutGetWidth(share), HalfBesideTheFixedItem(width), kTolerancePx)
            << "after a text change deep inside the 50% item";
        EXPECT_EQ(counted.Calls, 1) << "measure callbacks of the changed leaf in one pass";
    }

    YGNodeFreeRecursive(row);
}

// A 400 px row holds a content-sized container A (flex: 0 1 auto) and a 250 px item, so A is 150 px wide. A holds a
// content-sized container B and a 100 px item F (both flex: 0 1). B holds a 50% item with a text leaf in it. B's
// basis is that item at A's 150 px (75 px), not at the 400 px that the pass measures first (200 px).
TEST(PercentFlexBasis, AShrinkingContentSizedContainerTakesItsBasisFromTheWidthItIsLaidOutAt)
{
    if (!YogaAdapter::IsAvailable())
        GTEST_SKIP() << "Yoga not available";

    constexpr float kRowPx = 400.0f;
    constexpr float kSiblingPx = 250.0f;
    constexpr float kOuterPx = kRowPx - kSiblingPx;
    constexpr float kContainerBasisPx = 0.5f * kOuterPx;
    constexpr float kBasisSumPx = kContainerBasisPx + kFixedItemPx;
    constexpr float kOverflowPx = kBasisSumPx - kOuterPx;
    // F = 100 - 25 x 100 / 175 = 85.71 px: each item shrinks by its share of the summed bases.
    constexpr float kExpectedFixedPx = kFixedItemPx - kOverflowPx * kFixedItemPx / kBasisSumPx;
    constexpr float kExpectedContainerPx = kContainerBasisPx - kOverflowPx * kContainerBasisPx / kBasisSumPx;

    YGNodeRef row = AddFlexNode(nullptr, 0.0f, 1.0f, StyleLength::Auto());
    YGNodeRef outer = AddFlexNode(row, 0.0f, 1.0f, StyleLength::Auto());
    AddFlexNode(row, 0.0f, 0.0f, StyleLength::Px(kSiblingPx));
    YGNodeRef container = AddFlexNode(outer, 0.0f, 1.0f, StyleLength::Auto());
    YGNodeRef fixed = AddFlexNode(outer, 0.0f, 1.0f, StyleLength::Px(kFixedItemPx));
    YGNodeRef share = AddFlexNode(container, 0.0f, 0.0f, StyleLength::Percent(50.0f));
    YGNodeRef leaf = YogaAdapter::CreateNode();
    CountedLeaf counted;
    YGNodeSetContext(leaf, &counted);
    YGNodeSetMeasureFunc(leaf, &MeasureCountedLeaf);
    YGNodeInsertChild(share, leaf, 0);

    for (const char* layout : {"the first layout", "after a text change deep inside the 50% item"})
    {
        SCOPED_TRACE(layout);
        YogaAdapter::CalculateLayout(row, kRowPx, static_cast<float>(kViewportHeight));
        EXPECT_NEAR(YGNodeLayoutGetWidth(fixed), kExpectedFixedPx, kTolerancePx);
        EXPECT_NEAR(YGNodeLayoutGetWidth(container), kExpectedContainerPx, kTolerancePx);
        EXPECT_NEAR(YGNodeLayoutGetWidth(share), 0.5f * YGNodeLayoutGetWidth(container), kTolerancePx);
        YogaAdapter::MarkDirtyAndPropagate(leaf);
    }

    YGNodeFreeRecursive(row);
}

#endif // GE_HAVE_YOGA
