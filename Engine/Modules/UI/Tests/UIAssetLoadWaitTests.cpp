// The UI thread waits for the layouts and sheets that a window needs before it shows. While the imports of a scene
// hold every worker, the UI thread runs these loads itself.

#include <gtest/gtest.h>

#include "Jobs/HeldWorkers.h"
#include "UIRgTestHarness.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "UI/Assets/UIStyleAsset.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>

using namespace GameEngine;

namespace
{

// Files of one test in a folder of its own.
struct AssetFolder
{
    const std::filesystem::path Path =
        std::filesystem::temp_directory_path() / ("ui-load-wait-" + GUID::Generate().ToString());

    AssetFolder() { std::filesystem::create_directories(Path); }
    ~AssetFolder()
    {
        std::error_code error;
        std::filesystem::remove_all(Path, error);
    }
    void Write(const char* name, const char* text) const { std::ofstream(Path / name) << text; }
};

} // namespace

TEST(UIAssetLoadWait, LayoutsSheetsAndTheirImportsLoadWithEveryWorkerHeld)
{
    Rendering::IDevice* device = SharedHeadlessDevice();
    ASSERT_NE(device, nullptr);
    AssetFolder files;
    files.Write("panel.uxml", "<uielement class='panel'><uielement id='row'/></uielement>");
    files.Write("panel.css", "@import \"panel_base.css\"; .panel { width: 40px; }");
    files.Write("panel_base.css", ".panel { height: 20px; }");
    files.Write("control.css", "@import \"control_base.css\"; .control { width: 10px; }");
    files.Write("control_base.css", ".control { height: 10px; }");
    files.Write("window.css", "@import \"window_base.css\"; .window { width: 70px; }");
    files.Write("window_base.css", ".window { height: 70px; }");
    files.Write("theme.css", "@import \"theme_base.css\"; .theme { width: 90px; }");
    files.Write("theme_base.css", ".theme { height: 90px; }");
    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue reads{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(files.Path, &reads));
    assets.WaitForStartupScan();
    const GUID theme = assets.GetRegistry().GetAssetGUID(files.Path / "theme.css");
    ASSERT_FALSE(theme.IsNull());
    const GUID window = assets.GetRegistry().GetAssetGUID(files.Path / "window.css");
    ASSERT_FALSE(window.IsNull());

    UIManager ui(device, &assets);
    ui.SetRoot(std::make_unique<UIElement>());
    UIElement* root = ui.GetRootElement();
    auto panelOwner = std::make_unique<UIElement>();
    UIElement* panel = panelOwner.get();
    root->AddChild(std::move(panelOwner));
    auto controlOwner = std::make_unique<UIElement>();
    UIElement* control = controlOwner.get();
    control->RequestSubtreeStyleAssetPath("control.css");
    const size_t sheetsBefore = ui.GetStylesheets().size();

    EXPECT_TRUE(Tests::EndsWithEveryWorkerHeld(pool, [&] {
        EXPECT_TRUE(ui.InstantiateLayoutChildrenFromAssetPath(panel, "panel.uxml"));
        EXPECT_TRUE(ui.AttachStyleToSubtreeFromAssetPath(panel, "panel.css"));
        root->AddChild(std::move(controlOwner));
        const SharedPtr<Asset> style = assets.LoadAssetAsync(theme, AssetLoadPriority::High).get();
        const auto* sheet = dynamic_cast<const UIStyleAsset*>(style.get());
        ASSERT_NE(sheet, nullptr);
        EXPECT_TRUE(ui.AttachStyleFromAsset(*sheet));
        ASSERT_NE(assets.LoadAssetAsync(window, AssetLoadPriority::High).get(), nullptr);
        ui.AttachStyle(window);
    }));

    EXPECT_NE(panel->FindById("row"_sid), nullptr) << "the layout did not load";
    EXPECT_EQ(panel->GetStylesheets().size(), 2u) << "the sheet of the panel or its import is missing";
    EXPECT_EQ(control->GetStylesheets().size(), 2u) << "the sheet of the control or its import is missing";
    EXPECT_EQ(ui.GetStylesheets().size(), sheetsBefore + 4u) << "the theme, the window's sheet or an import is missing";
}
