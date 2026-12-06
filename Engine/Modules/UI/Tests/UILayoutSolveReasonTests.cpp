// The update profile names the terms that made a frame solve the layout, and is 0 on a frame that
// did not solve.

#include <gtest/gtest.h>

#include <memory>
#include <utility>

#include "Rendering/Core/Device.h"
#include "UI/Controls/Label.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIScaleSettings.h"
#include "UIRgTestHarness.h"

using namespace GameEngine;

namespace
{

using SolveReason = UIManager::UpdateProfileFrame::SolveReason;

// A root sized in px holds one label sized by its text, so only a text or viewport change moves layout.
struct SolveReasonFixture
{
    std::unique_ptr<Rendering::IDevice> Dev;
    std::unique_ptr<UIManager> Ui;
    UIElement* Root = nullptr;
    Label* Value = nullptr;

    bool Init()
    {
        Dev = MakeHeadlessDevice();
        if (!Dev)
            return false;
        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        Root = root.get();
        root->SetId("root");
        auto value = std::make_unique<Label>();
        Value = value.get();
        Value->SetId("value");
        Value->SetText("1");
        root->AddChild(std::move(value));

        Ui = std::make_unique<UIManager>(Dev.get());
        Ui->SetRoot(std::move(root));
        Ui->SetLayoutSizeOverride(400, 300);

        Stylesheet sheet{};
        EXPECT_TRUE(UIParsing::CSSParser::ParseStylesFromString(R"(
#root { display: flex; flex-direction: row; align-items: flex-start; width: 400px; height: 300px; }
#value { font-size: 16px; }
)",
                                                                 sheet));
        Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));

        Ui->SetUpdateProfilingEnabled(true);
        for (int i = 0; i < 6; ++i)
            Ui->Update(0.016f, /*interactive=*/false);
        return true;
    }

    uint32_t UpdateAndReadSolveReasons()
    {
        Ui->Update(0.016f, /*interactive=*/false);
        UIManager::UpdateProfileFrame frame;
        if (!Ui->GetLastUpdateProfileFrame(frame))
            return ~0u;
        return frame.SolveReasons;
    }
};

} // namespace

TEST(UILayoutSolveReasonTests, ATextThatChangesSizeSetsOnlyTheLayoutInputsBit)
{
    SolveReasonFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";

    EXPECT_EQ(f.UpdateAndReadSolveReasons(), 0u) << "a frame with no change solved the layout";

    const float widthBefore = f.Value->GetLayoutWidth();
    f.Value->SetText("22222");
    EXPECT_EQ(f.UpdateAndReadSolveReasons(), static_cast<uint32_t>(SolveReason::LayoutInputsChanged));
    ASSERT_NE(f.Value->GetLayoutWidth(), widthBefore) << "control: the new text must change the label's width";

    EXPECT_EQ(f.UpdateAndReadSolveReasons(), 0u) << "the frame after the text change solved again";
}

TEST(UILayoutSolveReasonTests, AViewportChangeSetsOnlyTheViewportBit)
{
    SolveReasonFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";

    EXPECT_EQ(f.UpdateAndReadSolveReasons(), 0u) << "a frame with no change solved the layout";

    f.Ui->SetLayoutSizeOverride(500, 300);
    EXPECT_EQ(f.UpdateAndReadSolveReasons(), static_cast<uint32_t>(SolveReason::ViewportChanged));

    EXPECT_EQ(f.UpdateAndReadSolveReasons(), 0u) << "the frame after the viewport change solved again";
}

// The solve runs when SolveReasons is not 0, so a request with no other change must still set its bit.
TEST(UILayoutSolveReasonTests, ARelayoutRequestAloneSolvesAndSetsOnlyItsBit)
{
    SolveReasonFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";

    EXPECT_EQ(f.UpdateAndReadSolveReasons(), 0u) << "a frame with no change solved the layout";

    f.Ui->RequestRelayout();
    EXPECT_EQ(f.UpdateAndReadSolveReasons(), static_cast<uint32_t>(SolveReason::RelayoutRequested))
        << "a frame after RequestRelayout() did not solve the layout";

    EXPECT_EQ(f.UpdateAndReadSolveReasons(), 0u) << "the frame after the request solved again";
}

TEST(UILayoutSolveReasonTests, ANewChildSetsTheChildrenBit)
{
    SolveReasonFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";

    EXPECT_EQ(f.UpdateAndReadSolveReasons(), 0u) << "a frame with no change solved the layout";

    f.Root->AddChild(std::make_unique<UIElement>());
    const uint32_t reasons = f.UpdateAndReadSolveReasons();
    EXPECT_NE(reasons & static_cast<uint32_t>(SolveReason::ChildrenChanged), 0u)
        << "a frame after AddChild read the reasons " << reasons;
}

// The viewport stays 400 x 300 px; the Height mode against a 150 px reference changes only the scale to 2.
TEST(UILayoutSolveReasonTests, AContentScaleChangeSetsOnlyTheContentScaleBit)
{
    SolveReasonFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";

    EXPECT_EQ(f.UpdateAndReadSolveReasons(), 0u) << "a frame with no change solved the layout";

    f.Ui->SetScaleSettings(UI::UIScaleSettings{UI::UIScaleMode::Height, 1920.0f, 150.0f});
    const uint32_t reasons = f.UpdateAndReadSolveReasons();
    EXPECT_EQ(reasons, static_cast<uint32_t>(SolveReason::ContentScaleChanged))
        << "a frame after a content scale change read the reasons " << reasons;
    EXPECT_FLOAT_EQ(f.Ui->GetContentScale(), 2.0f) << "control: the settings must change the scale";
}
