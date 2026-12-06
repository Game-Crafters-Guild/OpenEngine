// The route of a notice that has a dialog title: the Scene View's banner while a Scene View reaches its window's root,
// else the one-button dialog, once per notice.

#include <gtest/gtest.h>

#include "EditorContext.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

constexpr const char* kTitle = "Create failed";
constexpr const char* kText = "AI Program was not created in the folder \"Locked\". The Log has the details.";

UIElement* FindBanner(UIElement& layer)
{
    for (const auto& child : layer.GetChildren())
    {
        if (child->HasClass("scene-view-notice"))
            return child.get();
    }
    return nullptr;
}

class SceneViewNoticeOverlayTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        Ui.SetRoot(std::make_unique<UIElement>());
        SetSceneViewNoticeDialog([this](const std::string& title, const std::string& text) {
            DialogCalls.push_back({title, text});
        });
    }
    void TearDown() override { SetSceneViewNoticeDialog({}); }

    struct DialogCall
    {
        std::string Title;
        std::string Text;
    };

    UIManager Ui{nullptr};
    EditorContext Context;
    SceneViewNoticeOverlay Overlay{Context};
    std::vector<DialogCall> DialogCalls;
};

} // namespace

// A Scene View whose banner reaches the root shows the notice; the dialog stays closed.
TEST_F(SceneViewNoticeOverlayTests, ASceneViewOnScreenShowsTheBannerAndNoDialog)
{
    auto ownedLayer = std::make_unique<UIElement>();
    UIElement& layer = *ownedLayer;
    Ui.GetRootElement()->AddChild(std::move(ownedLayer));
    Overlay.Present(ViewOverlayView::Scene, layer, {});

    ShowSceneViewNoticeOrDialog(kTitle, kText);
    Overlay.Update();

    UIElement* banner = FindBanner(layer);
    ASSERT_NE(banner, nullptr);
    EXPECT_FALSE(banner->HasClass("hidden")) << "the banner of a Scene View on screen stayed hidden";
    EXPECT_TRUE(DialogCalls.empty()) << "the dialog opened while a Scene View was on screen";
}

// A Scene View that keeps its owner but does not reach the root, as an inactive dock tab, hands the notice to the
// dialog with the same title and text, once.
TEST_F(SceneViewNoticeOverlayTests, ASceneViewOffScreenHandsTheNoticeToTheDialogOnce)
{
    UIElement layer;
    layer.SetOwnerManager(&Ui);
    Overlay.Present(ViewOverlayView::Scene, layer, {});

    ShowSceneViewNoticeOrDialog(kTitle, kText);
    Overlay.Update();
    Overlay.Update();

    ASSERT_EQ(DialogCalls.size(), 1u) << "the dialog did not open once for a notice that no Scene View shows";
    EXPECT_EQ(DialogCalls.front().Title, kTitle);
    EXPECT_EQ(DialogCalls.front().Text, kText);
    UIElement* banner = FindBanner(layer);
    ASSERT_NE(banner, nullptr);
    EXPECT_TRUE(banner->HasClass("hidden")) << "the banner shows a notice that went to the dialog";
    layer.SetOwnerManager(nullptr);
}

} // namespace GameEngine::Editor
