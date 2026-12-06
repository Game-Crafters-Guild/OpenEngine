#pragma once

// A real UIManager over the editor's own stylesheets, so a measurement is the editor's layout and
// not a restatement of a test's own CSS. Shared by the inspector layout tests.

#include "SharedHeadlessDevice.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIStyle.h"
#include "UIRgTestHarness.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace InspectorLayoutTesting
{

// A relative path is under the editor's source tree. An absolute path, such as a UI module control's
// sheet under GE_UI_MODULE_SOURCE_DIR, reads as is.
inline std::string ReadEditorFile(const std::string& relativePath)
{
    const std::filesystem::path path = std::filesystem::path(GE_EDITOR_SOURCE_DIR) / relativePath;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// A UI module control's sheet has the Control origin, as the UIStyle asset parser gives it in the
// editor: a host sheet wins its equal-specificity ties.
inline GameEngine::StyleOrigin SheetOrigin(const std::string& path)
{
    return path.starts_with(GE_UI_MODULE_SOURCE_DIR) ? GameEngine::StyleOrigin::Control : GameEngine::StyleOrigin::Author;
}

// Reads, parses, and attaches each editor or UI-module control stylesheet in order, writing the
// first failure into `diagnostic`.
inline bool AddEditorSheets(GameEngine::UIManager& ui, std::span<const std::string_view> sheetPaths,
                            std::string& diagnostic)
{
    for (const std::string_view pathView : sheetPaths)
    {
        const std::string sheetPath(pathView);
        const std::string css = ReadEditorFile(sheetPath);
        if (css.empty())
        {
            diagnostic = "stylesheet did not read: " + sheetPath;
            return false;
        }
        GameEngine::Stylesheet sheet{};
        if (!GameEngine::UIParsing::CSSParser::ParseStylesFromString(css, sheet))
        {
            diagnostic = "stylesheet did not parse: " + sheetPath;
            return false;
        }
        sheet.SourceName = sheetPath;
        sheet.Origin = SheetOrigin(sheetPath);
        ui.AddStylesheet(std::make_shared<const GameEngine::Stylesheet>(std::move(sheet)));
    }
    return true;
}

inline GameEngine::UIElement* FindByClass(GameEngine::UIElement* root, const std::string& className)
{
    if (!root)
        return nullptr;
    if (root->HasClass(className))
        return root;
    for (const auto& child : root->GetChildren())
    {
        if (GameEngine::UIElement* found = FindByClass(child.get(), className))
            return found;
    }
    return nullptr;
}

struct InspectorLayoutFixture
{
    // First member: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;

    // Wide enough that a header row has slack to give its title, and tall enough that nothing a
    // test lays out is scrolled out of layout.
    uint32_t ViewportW = 800;
    uint32_t ViewportH = 600;

    // Editor sheets loaded after tokens.css (which carries the tokens the rules resolve, such as
    // --inspector-header-height) and inspector.css. A UI module control's sheet a test depends on
    // goes here too; it gets the Control origin (SheetOrigin).
    std::vector<std::string> ExtraSheets;
    // The asset manager of the UI manager, for a panel that binds its layout file; null for none.
    GameEngine::AssetManager* Assets = nullptr;

    GameEngine::Rendering::IDevice* Device = nullptr;
    std::unique_ptr<GameEngine::UIManager> Ui;
    std::string Diagnostic;

    bool Build(std::unique_ptr<GameEngine::UIElement> root)
    {
        Device = SharedHeadlessDevice();
        if (!Device)
        {
            Diagnostic = "no Vulkan device";
            return false;
        }
        Ui = std::make_unique<GameEngine::UIManager>(Device, Assets);
        Ui->SetLayoutSizeOverride(ViewportW, ViewportH);

        std::vector<std::string_view> sheets{"Assets/UI/theme/tokens.css", "Assets/UI/theme/core.css",
                                             "Assets/UI/theme/inspector.css"};
        sheets.reserve(sheets.size() + ExtraSheets.size());
        for (const std::string& extraSheet : ExtraSheets)
            sheets.emplace_back(extraSheet);
        if (!AddEditorSheets(*Ui, sheets, Diagnostic))
            return false;

        // Editor controls inherit their font from the dock root. A bare fixture root
        // otherwise uses the engine's initial font, changing intrinsic sizes and wrapping.
        auto dockRoot = std::make_unique<GameEngine::UIElement>();
        dockRoot->AddClass("dock-root");
        dockRoot->AddChild(std::move(root));
        Ui->SetRoot(std::move(dockRoot));
        // Update owns style resolution and the Yoga solve; nothing here reads a primitive, so the
        // frame is never rendered and no shader path has to resolve.
        for (int i = 0; i < kSettleFrames; ++i)
            Ui->Update(kFrameSeconds, /*interactive=*/true);
        return true;
    }

    // Solves the built tree once in a viewport `viewportW` px wide: one style pass, one layout and its post-layout.
    void SolveAtWidth(uint32_t viewportW)
    {
        ViewportW = viewportW;
        Ui->SetLayoutSizeOverride(ViewportW, ViewportH);
        Ui->Update(kFrameSeconds, /*interactive=*/true);
    }

private:
    static constexpr int kSettleFrames = 3;
    static constexpr float kFrameSeconds = 1.0f / 60.0f;
};

} // namespace InspectorLayoutTesting
