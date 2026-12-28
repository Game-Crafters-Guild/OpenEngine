#pragma once

// A real UIManager over the editor's own stylesheets, so a measurement is the editor's layout and
// not a restatement of a test's own CSS. Shared by the inspector layout tests.

#include "SharedHeadlessDevice.h"
#include "UI/Assets/CssImports.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIStyle.h"
#include "UIRgTestHarness.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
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

// Keep only the parsed sheets across a single layout sweep. Each new UIManager still resolves
// its own styles. A different file, different order or edited CSS must be read as authored.
struct ParsedEditorSheet
{
    std::string Text;
    GameEngine::StylesheetHandle Sheet;
};
using EditorSheets = std::vector<ParsedEditorSheet>;

// Reads and attaches each editor or UI-module control stylesheet in order, writing the
// first failure into `diagnostic`.
inline bool AddEditorSheets(GameEngine::UIManager& ui, std::span<const std::string_view> sheetPaths,
                            std::string& diagnostic, EditorSheets* reuse = nullptr)
{
    if (reuse)
        reuse->resize(sheetPaths.size());
    for (std::size_t i = 0; i < sheetPaths.size(); ++i)
    {
        const std::string sheetPath(sheetPaths[i]);
        std::string css = ReadEditorFile(sheetPath);
        if (css.empty())
        {
            diagnostic = "stylesheet did not read: " + sheetPath;
            return false;
        }
        ParsedEditorSheet* cached = reuse ? &(*reuse)[i] : nullptr;
        if (cached && cached->Sheet && cached->Sheet->SourceName == sheetPath && cached->Text == css)
        {
            ui.AddStylesheet(cached->Sheet);
            continue;
        }
        GameEngine::Stylesheet sheet{};
        if (!GameEngine::UIParsing::CSSParser::ParseStylesFromString(css, sheet))
        {
            diagnostic = "stylesheet did not parse: " + sheetPath;
            return false;
        }
        sheet.SourceName = sheetPath;
        sheet.Origin = SheetOrigin(sheetPath);
        auto parsed = std::make_shared<const GameEngine::Stylesheet>(std::move(sheet));
        ui.AddStylesheet(parsed);
        if (cached)
            *cached = {std::move(css), std::move(parsed)};
    }
    return true;
}

// The sheets that the editor's theme (Assets/UI/theme.css) imports, in its order: the one list of sheets that the
// editor loads for every panel. Empty, with the cause in `diagnostic`, when the theme does not read.
inline std::vector<std::string> EditorThemeSheets(std::string& diagnostic)
{
    constexpr std::string_view kThemeDir = "Assets/UI/";
    const std::string theme = ReadEditorFile(std::string(kThemeDir) + "theme.css");
    std::vector<std::string> sheets;
    for (const GameEngine::UI::CssImportStatement& statement : GameEngine::UI::FindTopLevelCssImports(theme))
        sheets.push_back(std::string(kThemeDir) + statement.Target);
    if (sheets.empty())
        diagnostic = "the editor theme has no sheet: " + std::string(kThemeDir) + "theme.css";
    return sheets;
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

    // The base sheets: every sheet of the editor's theme (EditorThemeSheets) when set, else tokens.css (which carries
    // the tokens the rules resolve, such as --inspector-header-height), core.css and inspector.css.
    bool UseEditorTheme = false;
    // Editor sheets loaded after the base sheets. A UI module control's sheet a test depends on goes here too; it
    // gets the Control origin (SheetOrigin).
    std::vector<std::string> ExtraSheets;
    EditorSheets* ReuseSheets = nullptr; // Optional, owned by the test across its fresh fixtures.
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

        std::vector<std::string> themeSheets;
        if (UseEditorTheme)
        {
            themeSheets = EditorThemeSheets(Diagnostic);
            if (themeSheets.empty())
                return false;
        }
        std::vector<std::string_view> sheets;
        if (UseEditorTheme)
            sheets.assign(themeSheets.begin(), themeSheets.end());
        else
            sheets = {"Assets/UI/theme/tokens.css", "Assets/UI/theme/core.css", "Assets/UI/theme/inspector.css"};
        sheets.reserve(sheets.size() + ExtraSheets.size());
        for (const std::string& extraSheet : ExtraSheets)
            sheets.emplace_back(extraSheet);
        if (!AddEditorSheets(*Ui, sheets, Diagnostic, ReuseSheets))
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
