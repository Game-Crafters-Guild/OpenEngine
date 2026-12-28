// The window of the color picker builds its own root, outside of the editor's layout. The theme gives that root
// the editor's text style, so a control without a text color of its own is readable there too.

#include <gtest/gtest.h>

#include "InspectorLayoutFixture.h"
#include "Panels/ColorPicker.h"
#include "Types/StringId.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/TextField.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr int kSettleFrames = 3;
constexpr float kFrameSeconds = 1.0f / 60.0f;

// The number field of a picker under a root with this class, laid out over the editor's theme.
struct ThemedPicker
{
    // First member: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    std::unique_ptr<UIManager> Ui;
    const TextInput* Number = nullptr;
    std::string Diagnostic;

    bool Build(Rendering::IDevice* device, const char* rootClass)
    {
        Ui = std::make_unique<UIManager>(device);
        Ui->SetLayoutSizeOverride(512, 512);
        const std::vector<std::string> theme = InspectorLayoutTesting::EditorThemeSheets(Diagnostic);
        const std::vector<std::string_view> sheets(theme.begin(), theme.end());
        if (sheets.empty() || !InspectorLayoutTesting::AddEditorSheets(*Ui, sheets, Diagnostic))
            return false;

        auto root = std::make_unique<UIElement>();
        root->AddClass(rootClass);
        auto picker = std::make_unique<ColorPicker>();
        auto* field = dynamic_cast<FloatField*>(picker->FindById(HashStringId("colorpicker-hdr-value")));
        Number = field ? EditorTesting::FindFirst<TextInput>(*field) : nullptr;
        root->AddChild(std::move(picker));
        Ui->SetRoot(std::move(root));
        for (int i = 0; i < kSettleFrames; ++i)
            Ui->Update(kFrameSeconds, /*interactive=*/true);
        return Number != nullptr;
    }
};

} // namespace

TEST(ColorPickerWindowTheme, TheBrightnessHasTheTextStyleOfTheOtherWindows)
{
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    ThemedPicker inWindow;
    ThemedPicker inEditor;
    ASSERT_TRUE(inWindow.Build(device, "colorpicker-window-root")) << inWindow.Diagnostic;
    ASSERT_TRUE(inEditor.Build(device, "dock-root")) << inEditor.Diagnostic;

    const VisualStyle& shown = inWindow.Number->GetResolvedStyle().Visual;
    const VisualStyle& expected = inEditor.Number->GetResolvedStyle().Visual;
    EXPECT_EQ(shown.Color, expected.Color);
    EXPECT_EQ(shown.FontSize, expected.FontSize);
    ASSERT_TRUE(shown.FontFamily && expected.FontFamily);
    EXPECT_EQ(*shown.FontFamily, *expected.FontFamily);
}
