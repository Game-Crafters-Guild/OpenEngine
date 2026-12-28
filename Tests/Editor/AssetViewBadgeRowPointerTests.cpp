// The Asset View's badge rows (the animation and HDRI exposure bubbles, the material shape pills,
// the filter and lens flare names) span the preview's width along its bottom edge. A press or a
// wheel beside a row's badges must reach the preview under the row, which drags, scrubs and zooms;
// only a badge that the user operates takes the pointer. The rows take their style from
// the panel's own ApplyAssetViewBadgeRowStyle. The panel itself drives a video player and GPU texture
// uploads, so it cannot be built here: the root and the preview below copy its root and image layout.
#include "Panels/AssetView/AssetViewBadgeRow.h"

#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <memory>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::DisplayMode;
using GameEngine::PositionType;
using GameEngine::StyleLength;
using GameEngine::UIElement;
using GameEngine::UIManager;
namespace Style = GameEngine::Style;

namespace
{

constexpr uint32_t kViewportW = 400;
constexpr uint32_t kViewportH = 300;
constexpr int kSettleFrames = 3;
constexpr float kFrameSeconds = 1.0f / 60.0f;
// The panel's badge sizes (AssetViewPanel.cpp): the animation and HDRI bubble, and a shape pill.
constexpr float kBubbleWidthPx = 300.0f;
constexpr float kBubbleHeightPx = 28.0f;
constexpr float kPillWidthPx = 60.0f;
constexpr float kPillHeightPx = 24.0f;
constexpr float kShapePillGapPx = 6.0f;
// How far beside a badge the pointer goes, and where it starts, in pixels.
constexpr float kBesideBadgePx = 20.0f;
constexpr float kStartPointPx = 10.0f;

std::unique_ptr<UIElement> MakeBadge(bool userOperates, float width, float height)
{
    auto badge = std::make_unique<UIElement>();
    badge->Style().Set(Style::Width, StyleLength::Px(width)).Set(Style::Height, StyleLength::Px(height));
    if (userOperates)
        badge->Style().Set(Style::PointerEvents, true);
    return badge;
}

// A UIManager with the panel's root, its preview image, and one badge row that the panel shows.
struct BadgeRowFixture
{
    // First member: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    std::unique_ptr<UIManager> Ui;
    UIElement* Image = nullptr;
    UIElement* Row = nullptr;
    std::vector<UIElement*> Badges;

    bool Build(std::vector<std::unique_ptr<UIElement>> badges)
    {
        auto root = std::make_unique<UIElement>();
        root->Style()
            .Set(Style::Position, PositionType::Relative)
            .Set(Style::Width, StyleLength::Percent(100.0f))
            .Set(Style::Height, StyleLength::Percent(100.0f));
        auto image = std::make_unique<UIElement>();
        image->Style()
            .Set(Style::Width, StyleLength::Percent(100.0f))
            .Set(Style::Height, StyleLength::Percent(100.0f));
        Image = image.get();
        root->AddChild(std::move(image));
        auto row = std::make_unique<UIElement>();
        GameEngine::ApplyAssetViewBadgeRowStyle(*row);
        row->Style().Set(Style::Display, DisplayMode::Flex).Set(Style::Gap, StyleLength::Px(kShapePillGapPx));
        Row = row.get();
        for (auto& badge : badges)
        {
            Badges.push_back(badge.get());
            row->AddChild(std::move(badge));
        }
        root->AddChild(std::move(row));

        GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            return false;
        Ui = std::make_unique<UIManager>(device);
        Ui->SetLayoutSizeOverride(kViewportW, kViewportH);
        Ui->SetRoot(std::move(root));
        Settle();
        // A first pointer position above the row, on the preview, so each check is a move.
        EXPECT_EQ(HoveredAt(kStartPointPx, kStartPointPx), Image) << "the start point is not on the preview";
        return true;
    }

    void Settle()
    {
        for (int frame = 0; frame < kSettleFrames; ++frame)
            Ui->Update(kFrameSeconds, /*interactive=*/true);
    }

    const UIElement* HoveredAt(float x, float y)
    {
        Ui->OnMouseMove(x, y);
        Settle();
        return Ui->GetHoveredElement();
    }

    float RowMiddleY() const { return Row->GetLayoutY() + Row->GetLayoutHeight() * 0.5f; }
};

// The pointer beside the first and last badge reaches the preview; on each badge it reaches the
// badge when the badge is one the user operates, else the preview.
void ExpectPointerBesideBadgesReachesThePreview(BadgeRowFixture& fixture, bool badgesTakeThePointer)
{
    ASSERT_FALSE(fixture.Badges.empty());
    const UIElement& first = *fixture.Badges.front();
    const UIElement& last = *fixture.Badges.back();
    ASSERT_GT(first.GetLayoutX() - kBesideBadgePx, fixture.Row->GetLayoutX());
    ASSERT_LT(last.GetLayoutX() + last.GetLayoutWidth() + kBesideBadgePx,
              fixture.Row->GetLayoutX() + fixture.Row->GetLayoutWidth());
    const float y = fixture.RowMiddleY();

    EXPECT_EQ(fixture.HoveredAt(first.GetLayoutX() - kBesideBadgePx, y), fixture.Image)
        << "left of the badges";
    EXPECT_EQ(fixture.HoveredAt(last.GetLayoutX() + last.GetLayoutWidth() + kBesideBadgePx, y), fixture.Image)
        << "right of the badges";
    for (const UIElement* badge : fixture.Badges)
    {
        const UIElement* expected = badgesTakeThePointer ? badge : fixture.Image;
        EXPECT_EQ(fixture.HoveredAt(badge->GetLayoutX() + badge->GetLayoutWidth() * 0.5f, y), expected)
            << "on a badge";
    }
}

} // namespace

// The animation and HDRI exposure rows: one bubble with arrows and a wheel step.
TEST(AssetViewBadgeRowPointer, ABubbleRowGivesThePointerBesideItsBubbleToThePreview)
{
    std::vector<std::unique_ptr<UIElement>> badges;
    badges.push_back(MakeBadge(/*userOperates=*/true, kBubbleWidthPx, kBubbleHeightPx));
    BadgeRowFixture fixture;
    if (!fixture.Build(std::move(badges)))
        GTEST_SKIP() << "no Vulkan device";
    ExpectPointerBesideBadgesReachesThePreview(fixture, /*badgesTakeThePointer=*/true);
}

// The material shape row: three pills, each a button.
TEST(AssetViewBadgeRowPointer, AShapeRowGivesThePointerBesideItsPillsToThePreview)
{
    std::vector<std::unique_ptr<UIElement>> badges;
    for (int pill = 0; pill < 3; ++pill)
        badges.push_back(MakeBadge(/*userOperates=*/true, kPillWidthPx, kPillHeightPx));
    BadgeRowFixture fixture;
    if (!fixture.Build(std::move(badges)))
        GTEST_SKIP() << "no Vulkan device";
    ExpectPointerBesideBadgesReachesThePreview(fixture, /*badgesTakeThePointer=*/true);
}

// The filter and lens flare rows: a name the user reads but does not operate.
TEST(AssetViewBadgeRowPointer, ANameRowGivesEveryPointToThePreview)
{
    std::vector<std::unique_ptr<UIElement>> badges;
    badges.push_back(MakeBadge(/*userOperates=*/false, kBubbleWidthPx, kPillHeightPx));
    BadgeRowFixture fixture;
    if (!fixture.Build(std::move(badges)))
        GTEST_SKIP() << "no Vulkan device";
    ExpectPointerBesideBadgesReachesThePreview(fixture, /*badgesTakeThePointer=*/false);
}

// A hidden row takes no point: the panel hides the rows that its preview does not use.
TEST(AssetViewBadgeRowPointer, AHiddenRowTakesNoPoint)
{
    std::vector<std::unique_ptr<UIElement>> badges;
    badges.push_back(MakeBadge(/*userOperates=*/true, kBubbleWidthPx, kBubbleHeightPx));
    BadgeRowFixture fixture;
    if (!fixture.Build(std::move(badges)))
        GTEST_SKIP() << "no Vulkan device";
    const UIElement& bubble = *fixture.Badges.front();
    const float x = bubble.GetLayoutX() + bubble.GetLayoutWidth() * 0.5f;
    const float y = fixture.RowMiddleY();
    fixture.Row->Style().Set(Style::Display, DisplayMode::None);
    fixture.Settle();
    EXPECT_EQ(fixture.HoveredAt(x, y), fixture.Image);
}
