// The Scene View camera popover laid out over the editor's own stylesheets: its arrow's middle lies on
// the middle of the toolbar button it opens from, where the panel sits free and where it is clamped.

#include <gtest/gtest.h>

#include "InspectorLayoutFixture.h"
#include "Panels/SceneCameraSettingsPopup.h"
#include "UI/UIElement.h"

#include <memory>

using GameEngine::SceneCameraSettingsPopup;
using GameEngine::UIElement;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

constexpr float kLayoutTolerancePx = 0.01f;
constexpr int kSettleFrames = 3;
constexpr float kFrameSeconds = 1.0f / 60.0f;

} // namespace

TEST(SceneCameraPopoverLayout, TheArrowsMiddleLiesOnTheMiddleOfItsButton)
{
    InspectorLayoutFixture fixture;
    fixture.ViewportW = 1200;
    fixture.ViewportH = 800;
    fixture.ExtraSheets = {"Assets/UI/theme/widgets.css"};
    auto root = std::make_unique<UIElement>();
    auto popup = std::make_unique<SceneCameraSettingsPopup>();
    SceneCameraSettingsPopup* camera = popup.get();
    root->AddChild(std::move(popup));
    if (!fixture.Build(std::move(root)))
        GTEST_SKIP() << fixture.Diagnostic;

    // A button in the middle of the toolbar, and one near the right edge that clamps the panel.
    for (const float buttonCenterX : {600.0f, 1150.0f})
    {
        SCOPED_TRACE(buttonCenterX);
        camera->ShowAt(buttonCenterX, 40.0f, static_cast<float>(fixture.ViewportW),
                       static_cast<float>(fixture.ViewportH));
        for (int frame = 0; frame < kSettleFrames; ++frame)
            fixture.Ui->Update(kFrameSeconds, /*interactive=*/true);
        const UIElement* arrow = FindByClass(camera, "camera-popover-arrow");
        ASSERT_NE(arrow, nullptr);
        ASSERT_GT(arrow->GetLayoutWidth(), 0.0f) << "the arrow is not laid out";
        EXPECT_NEAR(arrow->GetLayoutX() + arrow->GetLayoutWidth() * 0.5f, buttonCenterX, kLayoutTolerancePx);
    }
}
