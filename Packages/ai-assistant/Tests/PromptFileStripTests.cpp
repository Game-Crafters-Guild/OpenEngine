#include "AiAssistantSettings.h"
#include "PromptFiles/PromptFileDropZone.h"
#include "PromptFiles/PromptFileItem.h"
#include "PromptFiles/PromptFileStrip.h"
#include "PromptFiles/PromptFiles.h"
#include "PromptTextArea.h"
#include "Providers/IAgentProvider.h"
#include "Types/FormatNumber.h"
#include "Types/StringId.h"

#include "Assets/AssetManager.h"
#include "Assets/Packages/PackageMounts.h"
#include "Editor/Assets/EditorAssetActions.h"
#include "Editor/DragDropPayloads.h"
#include "FileSystem/FileReadQueue.h"
#include "Image/Encode.h"
#include "Image/ImageHeader.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Platform/Shell.h"
#include "SharedHeadlessDevice.h"
#include "Thumbnails/TextureThumbnailHandler.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/ITextMeasurable.h"
#include "UI/Interaction/Payload.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"
#include "UI/UITemplateNode.h"
#include "FixedScalePlatform.h"
#include "UIRgTestHarness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace std::chrono_literals;

namespace
{
constexpr auto kSettleTimeout = 5s;
// The conversation's pane of a narrow panel, where each file takes a row of its own.
constexpr float kPaneWidth = 356.0f;
constexpr float kPaneHeight = 600.0f;
// The border-top of `.prompt-file-scroll` in PromptPanel.css: the line above the strip.
constexpr float kScrollTopBorder = 1.0f;
constexpr float kLayoutTolerance = 0.5f;
constexpr const char* kPanelLayoutAssetPath = "ai-assistant:Editor/UI/panels/PromptPanel.uxml";

// A strip in a live UI with the staged package and the panel's stylesheet, in its scroller under the
// conversation's scroller as PromptPanel.uxml places it. Its reads run on a pool of its own, a stand-in
// serves the file dialog, and files are written under a folder of the test's own.
class PromptFileStripTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Root = std::filesystem::temp_directory_path() / "ai-prompt-file-strip-tests" /
                 ::testing::UnitTest::GetInstance()->current_test_info()->name();
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root / "files");
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            return;
        UIRegistration::RegisterBuiltInControls();
        ASSERT_TRUE(m_Assets.Initialize(m_Root / "host", &m_ReadQueue));
        ResolvedPackage package;
        package.Alias = "ai-assistant";
        package.Priority = kPackageMountPriorityBase;
        package.SourceKind = PackageSourceKind::Engine;
        package.RootDir = Platform::GetExecutablePath().parent_path() / "AiAssistantPanelFixtures" / "ai-assistant";
        package.AssetsDir = package.RootDir;
        ASSERT_TRUE(m_Assets.RegisterSource(MakeEnginePackageMount(package, m_Root / "host-cache")));
        const std::filesystem::path theme = Platform::GetExecutablePath().parent_path() / "Assets" / "UI" / "theme";
        std::ifstream tokensFile(theme / "tokens.css");
        ASSERT_TRUE(tokensFile) << "the editor's tokens.css not staged";
        std::ifstream cssFile(package.RootDir / "Editor" / "UI" / "panels" / "PromptPanel.css");
        ASSERT_TRUE(cssFile) << "PromptPanel.css not staged";
        // The editor's theme tokens come first, as in the editor; its core sheet hides `.hidden`, and the
        // panel relies on it.
        const std::string css =
            std::string((std::istreambuf_iterator<char>(tokensFile)), std::istreambuf_iterator<char>()) + "\n" +
            std::string((std::istreambuf_iterator<char>(cssFile)), std::istreambuf_iterator<char>()) +
            "\n.hidden { display: none; }\n";
        auto sheet = std::make_shared<Stylesheet>();
        ASSERT_TRUE(UIParsing::CSSParser::ParseStylesFromString(css, *sheet));

        m_Ui = std::make_unique<UIManager>(m_Device, &m_Assets);
        m_Ui->SetLayoutSizeOverride(static_cast<uint32_t>(kPaneWidth), static_cast<uint32_t>(kPaneHeight));
        auto pane = std::make_unique<UIElement>();
        pane->Style()
            .Set(Style::Display, DisplayMode::Flex)
            .Set(Style::FlexDir, FlexDirection::Column)
            .Set(Style::Width, StyleLength::Px(kPaneWidth))
            .Set(Style::Height, StyleLength::Px(kPaneHeight));
        Pane = pane.get();
        m_Ui->SetRoot(std::move(pane));
        Pane->AddStylesheet(sheet);
        auto history = std::make_unique<ScrollView>();
        history->AddClass("prompt-panel-history-scroll");
        History = history.get();
        Pane->AddChild(std::move(history));
        auto scroll = std::make_unique<ScrollView>();
        scroll->AddClass("prompt-file-scroll");
        Scroll = scroll.get();
        Pane->AddChild(std::move(scroll));
        auto strip = std::make_unique<PromptFileStrip>();
        strip->AddClass("prompt-file-strip");
        Strip = strip.get();
        Scroll->AddContent(std::move(strip));
        Strip->Bind(
            *Scroll, m_Pool, m_Root, PasteFolder(), [this]() { return Picked; },
            [this](std::size_t maxBytes) { return ReadClipboard(maxBytes); },
            [this](const std::string& text) { Status = text; });
    }

    // The folder the strip writes the pictures of pasted images into.
    std::filesystem::path PasteFolder() const { return m_Root / "pasted"; }

    // The stand-in for the system clipboard: it serves Clipboard and keeps the limit the strip gave.
    Platform::ClipboardImage ReadClipboard(std::size_t maxBytes)
    {
        ClipboardLimit = maxBytes;
        return Clipboard;
    }

    // A clipboard that holds `png`, a whole PNG file.
    void CopyPng(const std::vector<uint8_t>& png) { Clipboard = {Platform::ClipboardImageStatus::Image, png}; }

    void TearDown() override
    {
        // A test that stops at an assertion must not leave a thumbnail service that holds its locals.
        Editor::SetEditorAssetActions({});
        ReleaseReads();
        m_Ui.reset();
        std::filesystem::remove_all(m_Root);
    }

    std::filesystem::path Write(const std::string& name, const std::string& text) const
    {
        const std::filesystem::path path = m_Root / "files" / name;
        std::ofstream(path, std::ios::binary).write(text.data(), static_cast<std::streamsize>(text.size()));
        return path;
    }

    // A 4 x 4 gray PNG under the test's folder.
    std::filesystem::path WritePng(const std::string& name) const
    {
        constexpr uint32_t kSide = 4;
        const std::vector<uint8_t> pixels(kSide * kSide * 4, 200);
        const std::vector<uint8_t> png = Image::EncodePng(pixels, kSide, kSide);
        return Write(name, std::string(reinterpret_cast<const char*>(png.data()), png.size()));
    }

    // Runs UI frames until no file is being read; false when one still is after kSettleTimeout.
    bool Settle()
    {
        const auto deadline = std::chrono::steady_clock::now() + kSettleTimeout;
        while (Strip->IsLoading() && std::chrono::steady_clock::now() < deadline)
        {
            m_Ui->Update(0.0f, /*interactive=*/false);
            std::this_thread::sleep_for(1ms);
        }
        m_Ui->Update(0.0f, /*interactive=*/false);
        return !Strip->IsLoading();
    }

    void Add(std::vector<std::filesystem::path> paths) { Strip->Add(paths); }

    // Wait until every worker job has posted its Finish callback so the next Update runs with
    // IsLoading() == false from pass 0 (mirrors fast local reads finishing before the next frame).
    bool WaitForWorkerIdle() const
    {
        const auto deadline = std::chrono::steady_clock::now() + kSettleTimeout;
        while (m_Pool.GetIdleCountForTests() < kPoolWorkers && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        return m_Pool.GetIdleCountForTests() >= kPoolWorkers;
    }

    // Holds every worker of the strip's pool until ReleaseReads, so that no read lands. A worker waits at
    // most kSettleTimeout, so a failed test cannot hang. False when a worker did not start to wait.
    bool HoldReads()
    {
        for (size_t worker = 0; worker < kPoolWorkers; ++worker)
            m_Pool.EnqueueWork([this]() { HoldOneWorker(); });
        std::unique_lock lock(m_HoldMutex);
        return m_HoldChanged.wait_for(lock, kSettleTimeout, [this]() { return m_HeldWorkers == kPoolWorkers; });
    }

    void ReleaseReads()
    {
        {
            const std::lock_guard lock(m_HoldMutex);
            m_ReadsReleased = true;
        }
        m_HoldChanged.notify_all();
    }

    // Makes the strip follow a connection of `capabilities`, as the panel does when the connection changes.
    void Follow(const ProviderCapabilities& capabilities) { Strip->FollowConnection(capabilities); }

    // The item of the file at `index`.
    PromptFileItem& Item(size_t index) const
    {
        return *dynamic_cast<PromptFileItem*>(Strip->GetChildren().at(index).get());
    }

    // The label with class `labelClass` in `item`'s text column.
    const Label* ItemLabel(UIElement& item, const std::string& labelClass) const
    {
        UIElement* column = InspectorDrag::FindChildByClass(&item, "prompt-file-item-text");
        return dynamic_cast<const Label*>(InspectorDrag::FindChildByClass(column, labelClass));
    }

    // The text of the label with class `labelClass` in `item`'s text column.
    std::string Text(UIElement& item, const std::string& labelClass) const
    {
        return ItemLabel(item, labelClass)->GetText();
    }

    // The icon of the file at `index`.
    UIElement& Icon(size_t index) const
    {
        return *InspectorDrag::FindChildByClass(&Item(index), "prompt-file-item-icon");
    }

    // The remove button of the file at `index`.
    Button* RemoveButton(size_t index) const
    {
        return dynamic_cast<Button*>(InspectorDrag::FindChildByClass(&Item(index), "prompt-file-item-remove"));
    }

    // How many items show their remove button as focused.
    size_t FocusedRemoveButtons() const
    {
        size_t focused = 0;
        for (size_t index = 0; index < Strip->GetChildren().size(); ++index)
            if (RemoveButton(index)->IsPseudoFocused())
                ++focused;
        return focused;
    }

    bool HasDevice() const { return m_Device != nullptr; }

    // The lines that the tooltip template of `part` shows, top first, bound as the tooltip binds them; a
    // hidden line is left out. Empty when `part` has no template.
    std::vector<std::string> TooltipLines(const UIElement& part) const
    {
        const UIElement::TooltipTemplate* tooltipTemplate = part.GetTooltipTemplate();
        if (!tooltipTemplate)
            return {};
        UIElement bubble;
        if (!m_Ui->InstantiateLayoutChildrenFromAssetPath(&bubble, tooltipTemplate->LayoutPath))
            return {};
        tooltipTemplate->Binder(bubble);
        std::vector<std::string> lines;
        for (const std::unique_ptr<UIElement>& child : bubble.GetChildren())
        {
            const auto* line = dynamic_cast<const Label*>(child.get());
            if (line && !line->HasClass("hidden"))
                lines.push_back(line->GetText());
        }
        return lines;
    }

    // True when the last item lies whole inside the view of the strip's scroller.
    bool NewestItemInView() const
    {
        const UIElement& newest = *Strip->GetChildren().back();
        const float top = newest.GetLayoutY() - Strip->GetLayoutY();
        const float bottom = top + newest.GetLayoutHeight();
        const float viewTop = Scroll->GetScrollY();
        return top >= viewTop - kLayoutTolerance &&
               bottom <= viewTop + Scroll->GetViewportHeight() + kLayoutTolerance;
    }

    // The bottom edge of `element` in the pane.
    static float Bottom(const UIElement& element) { return element.GetLayoutY() + element.GetLayoutHeight(); }

    // The top and bottom of each row of items, from the strip's top edge. The items wrap, so a row starts
    // where an item's top is at or under the bottom of the row before.
    std::vector<std::pair<float, float>> Rows() const
    {
        std::vector<std::pair<float, float>> rows;
        for (const auto& child : Strip->GetChildren())
        {
            const float top = child->GetLayoutY() - Strip->GetLayoutY();
            const float bottom = top + child->GetLayoutHeight();
            if (!rows.empty() && top < rows.back().second)
                rows.back().second = std::max(rows.back().second, bottom);
            else
                rows.emplace_back(top, bottom);
        }
        return rows;
    }

    // First member: after the fixture's other members are gone, the shared device frees what they released.
    SharedDeviceReleaseRetirement m_Retirement;
    UIElement* Pane = nullptr;
    ScrollView* History = nullptr;
    ScrollView* Scroll = nullptr;
    PromptFileStrip* Strip = nullptr;
    std::vector<std::filesystem::path> Picked;
    Platform::ClipboardImage Clipboard;
    std::size_t ClipboardLimit = 0;
    std::string Status;
    std::filesystem::path m_Root;

private:
    static constexpr size_t kPoolWorkers = 2;

    void HoldOneWorker()
    {
        std::unique_lock lock(m_HoldMutex);
        ++m_HeldWorkers;
        m_HoldChanged.notify_all();
        m_HoldChanged.wait_for(lock, kSettleTimeout, [this]() { return m_ReadsReleased; });
    }

    std::mutex m_HoldMutex;
    std::condition_variable m_HoldChanged;
    size_t m_HeldWorkers = 0;
    bool m_ReadsReleased = false;
    // The executable's shared headless device (SharedHeadlessDevice.h); the fixture does not own it.
    Rendering::IDevice* m_Device = nullptr;
    JobSystem::WorkStealingThreadPool m_Pool{kPoolWorkers};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    AssetManager m_Assets;
    std::unique_ptr<UIManager> m_Ui;
    std::unique_ptr<UiRgHarness> m_Render;

public:
    // The strip's UI, for a test that clicks.
    UIManager& Ui() { return *m_Ui; }

    // Updates and draws one frame, so that each element holds the primitives it draws.
    void DrawFrame()
    {
        if (!m_Render)
            m_Render = std::make_unique<UiRgHarness>(m_Device);
        m_Ui->Update(0.016f, /*interactive=*/false);
        DriveUiRender(*m_Ui, *m_Render);
    }
};

Editor::AssetPathsDragPayload Paths(std::vector<std::filesystem::path> paths)
{
    Editor::AssetPathsDragPayload payload;
    payload.paths = std::move(paths);
    return payload;
}

// The wide side of a pasted image larger than a thumbnail, in pixels.
constexpr uint32_t kWideSide = 640;

// A gray PNG file, 3 x 2 unless named, as a program puts one on the clipboard.
std::vector<uint8_t> CopiedPng(uint32_t width = 3, uint32_t height = 2)
{
    const std::vector<uint8_t> pixels(static_cast<std::size_t>(width) * height * 4, 90);
    return Image::EncodePng(pixels, width, height);
}

// The files in `folder`; none when it does not exist.
size_t FilesIn(const std::filesystem::path& folder)
{
    std::error_code error;
    size_t files = 0;
    for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
        ++files;
    return files;
}

// The node with `id` under `node`, `node` included; null when there is none.
const UITemplateNode* FindNode(const UITemplateNode& node, const std::string& id)
{
    if (node.Id == id)
        return &node;
    for (const std::unique_ptr<UITemplateNode>& child : node.Children)
        if (const UITemplateNode* found = FindNode(*child, id))
            return found;
    return nullptr;
}

// The parent of the node with `id` under `node`; null when there is none.
const UITemplateNode* ParentOf(const UITemplateNode& node, const std::string& id)
{
    for (const std::unique_ptr<UITemplateNode>& child : node.Children)
    {
        if (child->Id == id)
            return &node;
        if (const UITemplateNode* found = ParentOf(*child, id))
            return found;
    }
    return nullptr;
}
} // namespace

TEST_F(PromptFileStripTests, AFileShowsAsBeingReadUntilItsReadLandsThenWithWhatItIs)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({Write("notes.md", "Widen the north road.")});
    ASSERT_EQ(Strip->GetChildren().size(), 1u);
    EXPECT_FALSE(Scroll->HasClass("hidden"));
    EXPECT_TRUE(Strip->IsLoading());
    EXPECT_TRUE(Strip->Files().empty()) << "a file being read is not sent";

    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->Files().size(), 1u);
    EXPECT_EQ(Text(Item(0), "prompt-file-item-name"), "notes.md");
    EXPECT_EQ(Text(Item(0), "prompt-file-item-detail"), "Text, 21 B");
    EXPECT_FALSE(Item(0).HasClass("prompt-file-item-loading"));
}

TEST_F(PromptFileStripTests, PickAddsTheFilesTheDialogReturns)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Picked = {Write("a.txt", "a"), Write("b.txt", "b")};
    Strip->Pick();
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->Files().size(), 2u);
    EXPECT_EQ(Strip->Files()[0].Name, "a.txt");
    EXPECT_EQ(Strip->Files()[1].Name, "b.txt");

    // A cancelled dialog returns nothing and changes nothing.
    Picked.clear();
    Strip->Pick();
    EXPECT_EQ(Strip->Files().size(), 2u);
}

TEST_F(PromptFileStripTests, AFileInTheStripAlreadyIsNotAddedTwice)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    const std::filesystem::path notes = Write("notes.md", "text");
    Add({notes});
    ASSERT_TRUE(Settle());
    Add({notes, m_Root / "files" / "." / "notes.md"});
    ASSERT_TRUE(Settle());
    EXPECT_EQ(Strip->Files().size(), 1u);
    EXPECT_EQ(Status, "notes.md is in the prompt already. notes.md is in the prompt already.");
}

TEST_F(PromptFileStripTests, TheRefusalsOfOneAddShowTogetherOnTheStatusLine)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({Write("empty.txt", ""), Write("data.bin", std::string("a\0b", 3)), Write("ok.txt", "ok")});
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->Files().size(), 1u);
    EXPECT_EQ(Strip->Files()[0].Name, "ok.txt");
    EXPECT_NE(Status.find("empty.txt is empty"), std::string::npos) << Status;
    EXPECT_NE(Status.find("data.bin is not a text file"), std::string::npos) << Status;
}

TEST_F(PromptFileStripTests, AFilePastTheFileLimitIsRefusedWithTheLimit)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    std::vector<std::filesystem::path> paths;
    for (size_t index = 0; index <= PromptFiles::kMaxFiles; ++index)
        paths.push_back(Write("file-" + std::to_string(index) + ".txt", "text"));
    Add(paths);
    ASSERT_TRUE(Settle());
    EXPECT_EQ(Strip->Files().size(), PromptFiles::kMaxFiles);
    EXPECT_NE(Status.find("file-" + std::to_string(PromptFiles::kMaxFiles) + ".txt was not added: a prompt holds at most " +
                          std::to_string(PromptFiles::kMaxFiles) + " files and folders"),
              std::string::npos)
        << Status;
}

// The reads land in any order; the file whose read lands last passes the budget.
TEST_F(PromptFileStripTests, ATextFilePastThePromptsTextBudgetIsRefusedByNameAndLeftOut)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    const size_t fitting = PromptFiles::kMaxPromptTextBytes / PromptFiles::kMaxTextFileBytes;
    std::vector<std::filesystem::path> paths;
    for (size_t index = 0; index <= fitting; ++index)
        paths.push_back(Write("log-" + std::to_string(index) + ".txt", std::string(PromptFiles::kMaxTextFileBytes, 'a')));
    Add(paths);
    ASSERT_TRUE(Settle());

    ASSERT_EQ(Strip->Files().size(), fitting);
    const std::string refused = " was not added: with it, the prompt's text files are larger than 256 KB";
    const size_t at = Status.find(refused);
    ASSERT_NE(at, std::string::npos) << Status;
    const std::string name = Status.substr(0, at);
    for (const PromptFile& file : Strip->Files())
        EXPECT_NE(file.Name, name) << "the refused file is not in the strip";
}

TEST_F(PromptFileStripTests, TheRemoveButtonRemovesItsFileAndClearEmptiesTheStrip)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({Write("a.txt", "a"), Write("b.txt", "b")});
    ASSERT_TRUE(Settle());
    Button* remove = RemoveButton(0);
    ASSERT_NE(remove, nullptr);
    EXPECT_EQ(remove->GetTooltip(), "Remove a.txt from the prompt");
    remove->TriggerClick();
    Ui().Update(0.0f, /*interactive=*/false);
    ASSERT_EQ(Strip->Files().size(), 1u);
    EXPECT_EQ(Strip->Files()[0].Name, "b.txt");

    Strip->Clear();
    EXPECT_TRUE(Strip->Files().empty());
    EXPECT_TRUE(Strip->GetChildren().empty());
    EXPECT_TRUE(Scroll->HasClass("hidden"));
}

// Tab moves from one remove button to the next, one at a time, and leaves the strip after the last.
TEST_F(PromptFileStripTests, TabMovesFromOneRemoveButtonToTheNextAndLeavesTheStripAfterTheLast)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({Write("a.txt", "a"), Write("b.txt", "b"), Write("c.txt", "c")});
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->GetChildren().size(), 3u);
    // The prompt's input, which follows the strip in the panel.
    auto after = std::make_unique<UIElement>();
    after->SetId("AfterTheStrip");
    after->SetFocusable(true);
    Pane->AddChild(std::move(after));
    Ui().Update(0.0f, /*interactive=*/true);

    Ui().FocusElement(RemoveButton(0));
    Ui().Update(0.0f, /*interactive=*/true);
    for (size_t index = 0; index < Strip->GetChildren().size(); ++index)
    {
        EXPECT_TRUE(RemoveButton(index)->IsPseudoFocused()) << "remove button " << index;
        EXPECT_EQ(FocusedRemoveButtons(), 1u) << "at remove button " << index;
        Ui().OnKey(Input::kKeyCode_Tab, Input::kKeyActionPress, 0);
        Ui().Update(0.0f, /*interactive=*/true);
    }
    EXPECT_EQ(Ui().GetFocusedElementId(), "AfterTheStrip");
    EXPECT_EQ(FocusedRemoveButtons(), 0u);
}

// With no file, the strip's scroller is hidden, and the conversation reaches the prompt. A hidden
// element keeps the layout values of its last laid-out frame, so the tests read its class.
TEST_F(PromptFileStripTests, AnEmptyStripsScrollerTakesNoHeight)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Ui().Update(0.0f, /*interactive=*/false);
    EXPECT_TRUE(Scroll->HasClass("hidden"));
    EXPECT_NEAR(Bottom(*History), kPaneHeight, kLayoutTolerance) << "the conversation meets the prompt";
}

// One file makes the scroller as tall as the strip's one row, right under the conversation.
TEST_F(PromptFileStripTests, OneFileMakesTheScrollerOneRowTall)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({Write("notes.md", "text")});
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->GetChildren().size(), 1u);
    const Box4& padding = Strip->GetLayoutPadding();
    const float row = Item(0).GetLayoutHeight();
    ASSERT_GT(row, 0.0f);
    EXPECT_NEAR(Strip->GetLayoutHeight() - padding.Top - padding.Bottom, row, kLayoutTolerance) << "one row";
    EXPECT_NEAR(Scroll->GetLayoutHeight(), kScrollTopBorder + Strip->GetLayoutHeight(), kLayoutTolerance)
        << "the strip under the line at the scroller's top";
    EXPECT_NEAR(Bottom(*History), Scroll->GetLayoutY(), kLayoutTolerance);
    EXPECT_NEAR(Bottom(*Scroll), kPaneHeight, kLayoutTolerance);
}

// More rows than the scroller shows: the scroller is three whole rows tall at the default and at the
// largest text size, its rows scroll, and the view at the strip's end starts between two rows, so no part
// of a row shows above. Once the strip is cleared, the scroller takes no height again.
TEST_F(PromptFileStripTests, MoreRowsThanTheScrollerHoldsScrollAndAClearedStripTakesNoHeight)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    constexpr size_t kShownRows = 3;
    std::vector<std::filesystem::path> paths;
    for (size_t index = 0; index < PromptFiles::kMaxFiles; ++index)
        paths.push_back(Write("file-" + std::to_string(index) + ".txt", "text"));
    Add(paths);
    ASSERT_TRUE(Settle());

    const float scale = AiAssistantSettings::kMaxTextSizePx / AiAssistantSettings::kDefaultTextSizePx;
    for (const float textScale : {1.0f, scale})
    {
        Pane->Style().SetCustomNumber("--prompt_text_scale"_sid, textScale);
        Pane->MarkDirtySubtree(UIElement::StyleDirty | UIElement::LayoutDirty | UIElement::VisualDirty);
        DrawFrame();
        DrawFrame();
        Scroll->SetScrollY(Scroll->GetContentHeight());
        DrawFrame();
        const std::vector<std::pair<float, float>> rows = Rows();
        ASSERT_GT(rows.size(), kShownRows) << "text scale " << textScale;
        const float shown = rows[kShownRows - 1].second + Strip->GetLayoutPadding().Bottom + kScrollTopBorder;
        EXPECT_NEAR(Scroll->GetLayoutHeight(), shown, kLayoutTolerance) << "three whole rows at " << textScale;
        EXPECT_GT(Scroll->GetContentHeight(), Scroll->GetViewportHeight() + kLayoutTolerance) << "the rows scroll";
        EXPECT_NEAR(History->GetLayoutHeight(), kPaneHeight - Scroll->GetLayoutHeight(), kLayoutTolerance);
        const float viewTop = Scroll->GetScrollY();
        for (const auto& [top, bottom] : rows)
            EXPECT_TRUE(bottom <= viewTop + kLayoutTolerance || top >= viewTop - kLayoutTolerance)
                << "a row from " << top << " to " << bottom << " is cut by the view's top at " << viewTop
                << ", text scale " << textScale;
    }

    // The drop frame trades 1 px of the strip's padding for its border: the scroller keeps its height.
    Pane->Style().SetCustomNumber("--prompt_text_scale"_sid, 1.0f);
    Pane->MarkDirtySubtree(UIElement::StyleDirty | UIElement::LayoutDirty | UIElement::VisualDirty);
    DrawFrame();
    DrawFrame();
    const float plainHeight = Scroll->GetLayoutHeight();
    Strip->ShowDropFrame(true);
    DrawFrame();
    DrawFrame();
    EXPECT_NEAR(Scroll->GetLayoutHeight(), plainHeight, kLayoutTolerance) << "the drop frame changes the scroller";
    Strip->ShowDropFrame(false);

    Strip->Clear();
    Ui().Update(0.0f, /*interactive=*/false);
    EXPECT_TRUE(Scroll->HasClass("hidden"));
    EXPECT_NEAR(Bottom(*History), kPaneHeight, kLayoutTolerance) << "the conversation meets the prompt again";
}

TEST_F(PromptFileStripTests, AFileThatChangesOrIsRemovedAfterItWasReadIsSentAsItWasRead)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    const std::filesystem::path notes = Write("notes.md", "first");
    Add({notes});
    ASSERT_TRUE(Settle());
    Write("notes.md", "second version");
    ASSERT_EQ(Strip->Files().size(), 1u);
    EXPECT_EQ(Strip->Files()[0].Bytes, "first");
    std::filesystem::remove(notes);
    ASSERT_EQ(Strip->Files().size(), 1u);
    EXPECT_EQ(Strip->Files()[0].Bytes, "first");
}

TEST_F(PromptFileStripTests, ASendWaitsForTheReadsAndIsHeldBackOverAConnectionThatSendsNoImages)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    // A GIF of 2 x 2 pixels: its signature and its logical screen descriptor.
    const std::string gif("GIF89a\x02\x00\x02\x00\x00\x00\x00", 13);
    Add({Write("walk.gif", gif), Write("notes.md", "text")});
    Follow({.SendsImages = true});
    EXPECT_EQ(Strip->SendRefusal(), "Wait until the files are read, then send again");

    ASSERT_TRUE(Settle());
    EXPECT_TRUE(Strip->SendRefusal().empty());
    Follow({});
    EXPECT_NE(Strip->SendRefusal().find("This connection cannot send images"), std::string::npos);
    EXPECT_EQ(Strip->Files().size(), 2u) << "a send held back keeps its files";
}

// A GIF wider than the Claude API takes: a connection that opens a project image itself takes it,
// and one that sends it as bytes refuses it by name when it is added and when it is sent.
TEST_F(PromptFileStripTests, AnImageOverTheApisLimitsJoinsOnlyAConnectionThatOpensItItself)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    // Its signature and its logical screen descriptor: 8001 x 2 pixels.
    const std::string wide("GIF89a\x41\x1f\x02\x00\x00\x00\x00", 13);
    const std::filesystem::path path = Write("wide.gif", wide);
    Follow({.SendsImages = true, .OpensProjectImages = true});
    Add({path});
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->Files().size(), 1u) << Status;
    EXPECT_TRUE(Strip->SendRefusal().empty());

    Follow({.SendsImages = true});
    EXPECT_NE(Strip->SendRefusal().find("wide.gif is 8001 x 2 pixels; the Claude API takes an image of at most 8000"),
              std::string::npos)
        << Strip->SendRefusal();
    Strip->Clear();
    Add({path});
    ASSERT_TRUE(Settle());
    EXPECT_TRUE(Strip->Files().empty());
    EXPECT_NE(Status.find("wide.gif is 8001 x 2 pixels"), std::string::npos) << Status;
    EXPECT_NE(Status.find("or choose Claude (Subscription)"), std::string::npos) << Status;
}

TEST_F(PromptFileStripTests, AFileRemovedBeforeItIsReadIsRefusedByName)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({m_Root / "files" / "gone.txt"});
    ASSERT_TRUE(Settle());
    EXPECT_TRUE(Strip->Files().empty());
    EXPECT_NE(Status.find("gone.txt could not be read"), std::string::npos) << Status;
}

TEST(PromptFileDropZoneTests, ADropOfFilesOrFoldersIsTakenAndADropOfNeitherIsRefusedWithTheReason)
{
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "ai-prompt-file-drop-tests";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "folder");
    const std::filesystem::path file = root / "notes.md";
    std::ofstream(file) << "text";

    PromptFileDropZone zone;
    std::vector<std::filesystem::path> dropped;
    zone.SetOnFilesDropped([&dropped](std::span<const std::filesystem::path> paths)
                           { dropped.assign(paths.begin(), paths.end()); });
    EXPECT_TRUE(zone.AcceptsPayload(UI::Interaction::GetPayloadTypeId<Editor::AssetPathsDragPayload>()));
    EXPECT_FALSE(zone.AcceptsPayload(UI::Interaction::GetPayloadTypeId<Editor::HierarchyEntityDragPayload>()));

    UI::Interaction::DropRequest missing;
    missing.payload = UI::Interaction::DragPayload::Create(Paths({root / "gone.txt"}));
    const UI::Interaction::DropFeedback refused = zone.CanDrop(missing);
    EXPECT_FALSE(refused.Allowed);
    EXPECT_EQ(refused.Reason, "Drop files or folders here to add them to the prompt");

    UI::Interaction::DropRequest folder;
    folder.payload = UI::Interaction::DragPayload::Create(Paths({root / "folder"}));
    EXPECT_TRUE(zone.CanDrop(folder).Allowed) << "a folder joins as a reference";

    UI::Interaction::DropRequest mixed;
    mixed.payload = UI::Interaction::DragPayload::Create(Paths({root / "folder", file}));
    EXPECT_TRUE(zone.CanDrop(mixed).Allowed);
    zone.PerformDrop(mixed);
    EXPECT_EQ(dropped, (std::vector<std::filesystem::path>{root / "folder", file}));
    std::filesystem::remove_all(root);
}

// The panel's two zones, joined as the panel joins them: a drop on either adds to the strip, and a drag
// over either shows one frame on both zones and on the strip.
TEST_F(PromptFileStripTests, TheJoinedZonesAddToTheStripAndShowOneFrame)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    PromptFileDropZone input;
    PromptFileDropZone stripZone;
    PromptFileDropZone::JoinDropArea(input, stripZone, *Strip);

    UI::Interaction::DropPreviewState over;
    over.Visible = true;
    over.Allowed = true;
    stripZone.SetDropPreview(over);
    EXPECT_TRUE(stripZone.HasClass("prompt-files-drop-allowed"));
    EXPECT_TRUE(input.HasClass("prompt-files-drop-allowed")) << "one frame for the whole prompt area";
    EXPECT_TRUE(Strip->HasClass("prompt-file-strip-drop-allowed"));
    stripZone.SetDropPreview(UI::Interaction::DropPreviewState{});
    EXPECT_FALSE(input.HasClass("prompt-files-drop-allowed"));
    EXPECT_FALSE(Strip->HasClass("prompt-file-strip-drop-allowed"));

    UI::Interaction::DropRequest notes;
    notes.payload = UI::Interaction::DragPayload::Create(Paths({Write("notes.md", "text")}));
    input.PerformDrop(notes);
    UI::Interaction::DropRequest plan;
    plan.payload = UI::Interaction::DragPayload::Create(Paths({Write("plan.md", "text")}));
    stripZone.PerformDrop(plan);
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->Files().size(), 2u) << "a drop on either zone adds to the strip";
    EXPECT_EQ(Strip->Files()[1].Name, "plan.md");
}

// The panel's layout makes the file strip's scroller a drop zone of its own, beside the input
// row's: a second batch of files can be dropped where the first batch shows.
TEST(PromptFileDropZoneTests, ThePanelLayoutMakesTheStripAndTheInputRowDropZones)
{
    const std::filesystem::path layout = Platform::GetExecutablePath().parent_path() / "AiAssistantPanelFixtures" /
                                         "ai-assistant" / "Editor" / "UI" / "panels" / "PromptPanel.uxml";
    std::ifstream file(layout, std::ios::binary);
    ASSERT_TRUE(file) << "PromptPanel.uxml not staged";
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::unique_ptr<UITemplateNode> root;
    ASSERT_TRUE(UIParsing::XMLParser::ParseLayoutTemplateFromString(text, root));

    // The parser keeps a tag name in lower case.
    constexpr const char* kDropZoneTag = "promptfiledropzone";
    const UITemplateNode* stripParent = ParentOf(*root, "PromptFileScroll");
    ASSERT_NE(stripParent, nullptr);
    EXPECT_EQ(stripParent->TagName, kDropZoneTag);
    EXPECT_EQ(stripParent->Id, "PromptFileDropArea");
    const UITemplateNode* inputRow = FindNode(*root, "PromptInputRow");
    ASSERT_NE(inputRow, nullptr);
    EXPECT_EQ(inputRow->TagName, kDropZoneTag);
}

// A folder of the project joins the strip as a folder item, by its path in the project, and
// holds back a send over a connection that cannot read the project.
TEST_F(PromptFileStripTests, AFolderJoinsAsAFolderItemAndHoldsBackASendOverAConnectionThatCannotReadTheProject)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    std::filesystem::create_directories(m_Root / "files" / "maps");
    Add({m_Root / "files" / "maps", Write("notes.md", "text")});
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->Files().size(), 2u);
    EXPECT_EQ(Strip->Files()[0].Kind, PromptFileKind::Folder);
    EXPECT_EQ(Strip->Files()[0].BlockPath, "files/maps");
    EXPECT_EQ(Text(Item(0), "prompt-file-item-name"), "maps");
    EXPECT_EQ(Text(Item(0), "prompt-file-item-detail"), "files") << "the folder it is in";
    EXPECT_TRUE(Item(0).HasClass("prompt-file-item-folder"));
    EXPECT_TRUE(Icon(0).HasClass("icon-folder"));
    EXPECT_FALSE(Item(1).HasClass("prompt-file-item-folder"));
    EXPECT_FALSE(Icon(1).HasClass("icon-folder"));
    EXPECT_TRUE(Status.empty()) << Status;

    Follow({.ReadsProjectFiles = true});
    EXPECT_TRUE(Strip->SendRefusal().empty());
    Follow({});
    EXPECT_EQ(Strip->SendRefusal(), PromptFiles::FoldersSendRefusal(1, false));
    EXPECT_EQ(Strip->Files().size(), 2u) << "a send held back keeps its files";
}

// The folder refusal wraps inside the status row of the panel's own layout (PromptPanel.uxml) at 320 and
// 478 px. The panel builds the text size slider in C++, so a stand-in of its width takes its place. The
// line counts go into the test's record.
TEST_F(PromptFileStripTests, TheFolderRefusalWrapsInsideTheStatusRowOfANarrowPanel)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    // The width of `.item-size-slider` (ItemSizeSlider.css), which the text size host holds.
    constexpr float kTextSizeSliderWidth = 102.0f;
    struct Case
    {
        float Width;
        const UIElement* Panel;
        const Label* Status;
    };
    std::vector<Case> cases = {{320.0f, nullptr, nullptr}, {478.0f, nullptr, nullptr}};
    for (Case& sized : cases)
    {
        auto panel = std::make_unique<UIElement>();
        panel->Style()
            .Set(Style::Display, DisplayMode::Flex)
            .Set(Style::FlexDir, FlexDirection::Column)
            .Set(Style::FlexShrink, 0.0f)
            .Set(Style::Width, StyleLength::Px(sized.Width))
            .Set(Style::Height, StyleLength::Px(kPaneHeight));
        ASSERT_TRUE(Ui().InstantiateLayoutChildrenFromAssetPath(panel.get(), kPanelLayoutAssetPath));
        auto* status = dynamic_cast<Label*>(panel->FindById("PromptStatusLabel"_sid));
        UIElement* host = panel->FindById("PromptTextSizeHost"_sid);
        ASSERT_NE(status, nullptr);
        ASSERT_NE(host, nullptr);
        // The label without its one-line minimum height, so that the text alone sets its height.
        status->Style().Set(Style::MinHeight, StyleLength::Px(0.0f));
        status->SetText(PromptFiles::FoldersSendRefusal(1, false));
        auto slider = std::make_unique<UIElement>();
        slider->Style().Set(Style::Width, StyleLength::Px(kTextSizeSliderWidth));
        host->AddChild(std::move(slider));
        sized.Panel = panel.get();
        sized.Status = status;
        Pane->AddChild(std::move(panel));
    }
    // One line of the same label, for the count; it does not grow in the pane's column as the status
    // label grows along the row.
    auto reference = std::make_unique<Label>();
    reference->AddClass("prompt-panel-status");
    reference->Style()
        .Set(Style::MinHeight, StyleLength::Px(0.0f))
        .Set(Style::FlexGrow, 0.0f)
        .Set(Style::FlexShrink, 0.0f);
    reference->SetText("Ready");
    const Label* oneLine = reference.get();
    Pane->AddChild(std::move(reference));
    Ui().Update(0.0f, /*interactive=*/false);

    for (const Case& sized : cases)
    {
        const Label& status = *sized.Status;
        const float statusRight = status.GetLayoutX() + status.GetLayoutWidth();
        EXPECT_LE(statusRight, sized.Panel->GetLayoutX() + sized.Width + kLayoutTolerance)
            << "the text stays in the panel at " << sized.Width << " px";
        EXPECT_LE(status.GetLayoutHeight(), status.GetParent()->GetLayoutHeight() + kLayoutTolerance)
            << "the row holds every line at " << sized.Width << " px";
        const float padding = status.GetLayoutPadding().Bottom;
        const float lineHeight = oneLine->GetLayoutHeight() - padding;
        ASSERT_GT(lineHeight, 0.0f);
        const int lines = static_cast<int>(std::lround((status.GetLayoutHeight() - padding) / lineHeight));
        EXPECT_GT(lines, 1) << "the refusal wraps at " << sized.Width << " px: label " << status.GetLayoutWidth()
                            << " x " << status.GetLayoutHeight() << ", one line " << oneLine->GetLayoutHeight();
        RecordProperty("status_lines_" + std::to_string(static_cast<int>(sized.Width)), lines);
    }
}

// The panel's layout declares no status: the line stays empty until the panel's first update writes the
// state of the setup check, so "Ready" shows only after a check passed.
TEST_F(PromptFileStripTests, ThePanelsStatusLineSaysNothingBeforeTheFirstUpdate)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    auto panel = std::make_unique<UIElement>();
    ASSERT_TRUE(Ui().InstantiateLayoutChildrenFromAssetPath(panel.get(), kPanelLayoutAssetPath));
    const auto* status = dynamic_cast<const Label*>(panel->FindById("PromptStatusLabel"_sid));
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->GetText(), "");
}

// The remove button is a target of at least 24 x 24 px, from the item's own sheet.
TEST_F(PromptFileStripTests, TheRemoveButtonIsATargetOfAtLeast24Pixels)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    constexpr float kMinTarget = 24.0f;
    Add({Write("notes.md", "text")});
    ASSERT_TRUE(Settle());
    Ui().Update(0.0f, /*interactive=*/false);
    EXPECT_GE(RemoveButton(0)->GetLayoutWidth(), kMinTarget);
    EXPECT_GE(RemoveButton(0)->GetLayoutHeight(), kMinTarget);
}

// An item whose name is too long for its row takes the whole row before the name is cut, so that no free
// width stays beside a cut name. Its remove button stays in the row.
TEST_F(PromptFileStripTests, ALongNameTakesTheWholeRowBeforeItIsCut)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({Write("harbor-approach-at-dusk-from-the-northern-reaches-with-the-lighthouse-notes.md", "text")});
    ASSERT_TRUE(Settle());
    DrawFrame();

    const float rowRight = Strip->GetLayoutX() + Strip->GetLayoutWidth() - Strip->GetLayoutPadding().Right;
    EXPECT_NEAR(Item(0).GetLayoutX() + Item(0).GetLayoutWidth(), rowRight, kLayoutTolerance)
        << "the item stops before the end of its row";
    const Label* name = ItemLabel(Item(0), "prompt-file-item-name");
    ASSERT_NE(name, nullptr);
    EXPECT_TRUE(name->GetTextMeasurable()->WasLastRunEllipsized()) << "the name fits the row, so this checks nothing";
    EXPECT_LE(RemoveButton(0)->GetLayoutX() + RemoveButton(0)->GetLayoutWidth(), rowRight + kLayoutTolerance)
        << "the remove button is pushed out of the row";
}

// A folder item's detail is its path in the project, cut in its middle when long. Its tooltip says what
// the editor sends, then names the folder and its path, one line each.
TEST_F(PromptFileStripTests, AFolderItemShowsItsProjectPathAndSaysThatOnlyThePathIsSent)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    const std::filesystem::path deep = m_Root / "files" / "Levels" / "NorthernReaches" / "Harbor" / "Maps";
    std::filesystem::create_directories(deep);
    Follow({.ReadsProjectFiles = true});
    Add({deep});
    ASSERT_TRUE(Settle());
    const std::string path = "files/Levels/NorthernReaches/Harbor/Maps";
    EXPECT_EQ(Text(Item(0), "prompt-file-item-detail"), "files/Levels/NorthernReaches/Harbor")
        << "the folder it is in, whole: the label cuts it to its width";
    const std::vector<std::string> expected = {
        "The editor sends only the path of this folder, not the files in it.", "Maps", path};
    EXPECT_EQ(TooltipLines(Item(0)), expected) << "the tooltip names the whole path";

    // A folder at the top of the project is in the project.
    Add({m_Root / "files"});
    ASSERT_TRUE(Settle());
    EXPECT_EQ(Text(Item(1), "prompt-file-item-detail"), "In the project");
}

// A folder item shows at once that the selected connection cannot look in it: the warning mark, and
// the warning first in its tooltip, for one folder. The mark and the warning go when the connection
// changes to one that reads the project.
TEST_F(PromptFileStripTests, AFolderItemIsMarkedWhileTheConnectionCannotReadTheProject)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    std::filesystem::create_directories(m_Root / "files" / "maps");
    Follow({});
    Add({m_Root / "files" / "maps", Write("notes.md", "text")});
    ASSERT_TRUE(Settle());
    EXPECT_TRUE(Item(0).HasClass("prompt-file-item-warned"));
    const std::string note = "The editor sends only the path of this folder, not the files in it.";
    const std::vector<std::string> warned = {PromptFiles::FoldersSendRefusal(1, false), note, "maps", "files/maps"};
    EXPECT_EQ(TooltipLines(Item(0)), warned);
    EXPECT_NE(warned[0].find("Remove the folder from"), std::string::npos) << "one folder: " << warned[0];
    EXPECT_FALSE(Item(1).HasClass("prompt-file-item-warned")) << "a text file reaches every connection";
    EXPECT_EQ(Item(1).GetTooltip(), "notes.md");

    Follow({.ReadsProjectFiles = true});
    EXPECT_FALSE(Item(0).HasClass("prompt-file-item-warned"));
    const std::vector<std::string> unwarned = {note, "maps", "files/maps"};
    EXPECT_EQ(TooltipLines(Item(0)), unwarned);
}

// The remove button keeps its tooltip with its own class: a pointer that rests on it shows the tooltip.
TEST_F(PromptFileStripTests, ThePointerOnARemoveButtonShowsItsTooltip)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({Write("notes.md", "text")});
    ASSERT_TRUE(Settle());
    Ui().Update(0.0f, /*interactive=*/true);
    const Button* remove = RemoveButton(0);
    Ui().OnMouseMove(remove->GetLayoutX() + remove->GetLayoutWidth() * 0.5f,
                     remove->GetLayoutY() + remove->GetLayoutHeight() * 0.5f);
    // Past the 0.5 s hover delay, then frames for the bubble to measure and place.
    for (int frame = 0; frame < 4; ++frame)
        Ui().Update(0.3f, /*interactive=*/true);
    const UIElement* bubble = Pane->FindById("ui-tooltip-wrapper"_sid);
    const auto* text = dynamic_cast<const Label*>(Pane->FindById("ui-tooltip-text"_sid));
    ASSERT_NE(bubble, nullptr) << "no tooltip shown";
    ASSERT_NE(text, nullptr);
    EXPECT_GT(bubble->GetLayoutWidth(), 0.0f) << "no tooltip shown";
    EXPECT_GE(bubble->GetLayoutX(), 0.0f) << "the tooltip is parked off the window";
    EXPECT_EQ(text->GetText(), "Remove notes.md from the prompt");
}

// After an add, the strip shows its newest item: after one add of more files than the scroller shows,
// and after an add to a strip that scrolls already and shows its first row.
TEST_F(PromptFileStripTests, AnAddScrollsTheStripToItsNewestItem)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    constexpr size_t kTwelveItems = 12;
    std::vector<std::filesystem::path> paths;
    for (size_t index = 0; index < kTwelveItems; ++index)
        paths.push_back(Write("file-" + std::to_string(index) + ".txt", "text"));
    Add(paths);
    ASSERT_TRUE(Settle());
    ASSERT_GT(Scroll->GetContentHeight(), Scroll->GetViewportHeight() + kLayoutTolerance) << "the rows scroll";
    EXPECT_TRUE(NewestItemInView()) << "one add of 12: scrolled to " << Scroll->GetScrollY();

    Scroll->SetScrollY(0.0f);
    Ui().Update(0.0f, /*interactive=*/false);
    ASSERT_FALSE(NewestItemInView()) << "the first row shows";
    Add({Write("late.md", "text")});
    ASSERT_TRUE(Settle());
    EXPECT_TRUE(NewestItemInView()) << "an add to a strip that scrolls: scrolled to " << Scroll->GetScrollY();
}

// A user scroll while the strip follows its end stops the follow: the strip stays where the user scrolled.
// The reads are held, so the follow lasts past the first update; one read before loads the item's assets.
TEST_F(PromptFileStripTests, AUserScrollStopsTheStripFollowingItsEnd)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Add({Write("first.txt", "text")});
    ASSERT_TRUE(Settle());
    Strip->Clear();
    constexpr size_t kTwelveItems = 12;
    std::vector<std::filesystem::path> paths;
    for (size_t index = 0; index < kTwelveItems; ++index)
        paths.push_back(Write("file-" + std::to_string(index) + ".txt", "text"));
    ASSERT_TRUE(HoldReads()) << "the pool's workers did not start to wait";
    Add(paths);
    Ui().Update(0.0f, /*interactive=*/false);
    ASSERT_TRUE(Strip->IsLoading()) << "a read landed while the reads were held";
    ASSERT_GT(Scroll->GetScrollY(), 0.0f) << "the strip follows its end";

    Scroll->SetScrollY(0.0f);
    Pane->MarkDirtySubtree(UIElement::LayoutDirty);
    Ui().Update(0.0f, /*interactive=*/false);
    ReleaseReads();
    ASSERT_TRUE(Settle());
    Pane->MarkDirtySubtree(UIElement::LayoutDirty);
    Ui().Update(0.0f, /*interactive=*/false);
    EXPECT_EQ(Scroll->GetScrollY(), 0.0f) << "the strip stays where the user scrolled";
}

// The line above the strip is the top of the strip's scroller: it runs over the scroller's whole width,
// and the scroll bar starts under it.
TEST_F(PromptFileStripTests, TheLineAboveTheStripRunsOverTheScrollBar)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    std::vector<std::filesystem::path> paths;
    for (size_t index = 0; index < PromptFiles::kMaxFiles; ++index)
        paths.push_back(Write("file-" + std::to_string(index) + ".txt", "text"));
    Add(paths);
    ASSERT_TRUE(Settle());
    ASSERT_GT(Scroll->GetContentHeight(), Scroll->GetViewportHeight() + kLayoutTolerance) << "the rows scroll";
    const UIElement* bar = Scroll->GetVerticalScrollbar();
    ASSERT_NE(bar, nullptr);
    EXPECT_NEAR(Scroll->GetLayoutWidth(), kPaneWidth, kLayoutTolerance) << "the line spans the pane";
    EXPECT_NEAR(Scroll->GetClipViewport()->GetLayoutY() - Scroll->GetLayoutY(), kScrollTopBorder, kLayoutTolerance)
        << "the line is above the scrolled rows";
    EXPECT_GE(bar->GetLayoutY(), Scroll->GetLayoutY() + kScrollTopBorder - kLayoutTolerance)
        << "the scroll bar starts under the line";
}

// At the largest text size, the detail line of a folder with a long path ends in an ellipsis before the
// remove button: its last glyph ends left of the button.
TEST_F(PromptFileStripTests, AtTheLargestTextSizeTheDetailLineEndsBeforeTheRemoveButton)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    const std::filesystem::path deep = m_Root / "files" / "Levels" / "NorthernReaches" / "Harbor" / "Maps";
    std::filesystem::create_directories(deep);
    Follow({.ReadsProjectFiles = true});
    Add({deep});
    ASSERT_TRUE(Settle());
    // The font size of `.prompt-file-item-detail` at the default text size.
    constexpr float kDetailFontPx = 12.0f;
    const float scale = AiAssistantSettings::kMaxTextSizePx / AiAssistantSettings::kDefaultTextSizePx;
    Pane->Style().SetCustomNumber("--prompt_text_scale"_sid, scale);
    Pane->MarkDirtySubtree(UIElement::StyleDirty | UIElement::LayoutDirty | UIElement::VisualDirty);
    DrawFrame();

    UIElement* column = InspectorDrag::FindChildByClass(&Item(0), "prompt-file-item-text");
    const UIElement* detail = InspectorDrag::FindChildByClass(column, "prompt-file-item-detail");
    ASSERT_NE(detail, nullptr);
    EXPECT_NEAR(detail->GetResolvedStyle().Visual.FontSize, kDetailFontPx * scale, 0.01f) << "the largest text size";
    float glyphsRight = 0.0f;
    int glyphs = 0;
    for (uint16_t index = 0;; ++index)
    {
        const UI::UIPrimitive* primitive = Ui().PeekPrimitiveForTesting(*detail, index);
        if (!primitive)
            break;
        if (UI::GetMode(primitive->ModeAndFlags) != UI::PrimitiveMode::Slug)
            continue;
        glyphsRight = std::max(glyphsRight, primitive->X + primitive->W);
        ++glyphs;
    }
    ASSERT_GT(glyphs, 0) << "the detail line drew no glyph";
    EXPECT_LE(glyphsRight, RemoveButton(0)->GetLayoutX() + kLayoutTolerance)
        << "the detail line runs into the remove button";
    // One cut, in the middle of the folder's whole parent path, by the label's width: both ends stay.
    EXPECT_EQ(Text(Item(0), "prompt-file-item-detail"), "files/Levels/NorthernReaches/Harbor");
    EXPECT_EQ(detail->GetResolvedStyle().Visual.TextOverflow, TextOverflowMode::EllipsisMiddle);
    EXPECT_TRUE(detail->GetTextMeasurable()->WasLastRunEllipsized()) << "the path is cut at this size";
}

// Each item shows what it is: a text file the editor's glyph of its asset type (a Markdown file the
// document glyph, a C# file the code glyph, a scene the scene glyph), a folder the folder glyph, and an
// image its own thumbnail from the editor's thumbnail service, at twice the 32 px it shows. A name or a
// path that is too long is cut in its middle by the label, so the extension and the last folder stay.
TEST_F(PromptFileStripTests, EachItemShowsTheIconOfItsTypeAndAnImageShowsItsThumbnail)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    struct ThumbnailAsk
    {
        std::filesystem::path Path;
        int SizePx = 0;
        bool OnThumbnailElement = false;
        // The service can answer at once (a repeated request) through the element's post handle;
        // the post is dropped while the item is not in the UI tree.
        bool AnswerAtOnceReachesTheItem = false;
    };
    std::vector<ThumbnailAsk> asked;
    Editor::EditorAssetActions actions;
    actions.ShowThumbnail = [&asked](UIElement& element, const std::filesystem::path& path, int sizePx)
    {
        const bool posted = element.GetPostHandle().Post([]() {});
        asked.push_back({path, sizePx, element.HasClass("prompt-file-item-thumbnail"), posted});
    };
    Editor::SetEditorAssetActions(actions);

    const std::filesystem::path shot = WritePng("shot.png");
    std::filesystem::create_directories(m_Root / "files" / "maps");
    Add({Write("notes.md", "# Plan"), Write("Mover.cs", "class Mover {}"), Write("north.scene", "{}"), shot,
         m_Root / "files" / "maps"});
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Strip->GetChildren().size(), 5u);

    EXPECT_TRUE(Icon(0).HasClass("asset-type-icon"));
    EXPECT_TRUE(Icon(0).HasClass("icon-unknown")) << "a Markdown file: the document glyph";
    EXPECT_TRUE(Icon(1).HasClass("icon-script"));
    EXPECT_TRUE(Icon(2).HasClass("icon-scene"));
    EXPECT_TRUE(Icon(3).HasClass("prompt-file-item-thumbnail"));
    EXPECT_FALSE(Icon(3).HasClass("asset-type-icon")) << "an image shows its own picture, not a glyph";
    EXPECT_TRUE(Icon(4).HasClass("asset-type-icon"));
    EXPECT_TRUE(Icon(4).HasClass("icon-folder"));
    ASSERT_FALSE(asked.empty()) << "the image asked the thumbnail service";
    for (const ThumbnailAsk& ask : asked)
    {
        EXPECT_EQ(ask.Path, shot) << "only the image asks for a thumbnail";
        EXPECT_EQ(ask.SizePx, 64);
        EXPECT_TRUE(ask.OnThumbnailElement);
        EXPECT_TRUE(ask.AnswerAtOnceReachesTheItem) << "a picture answered at once would be dropped";
    }

    const UIElement* name = ItemLabel(Item(0), "prompt-file-item-name");
    EXPECT_EQ(name->GetResolvedStyle().Visual.TextOverflow, TextOverflowMode::EllipsisMiddle);
    const UIElement* folderPath = ItemLabel(Item(4), "prompt-file-item-detail");
    EXPECT_TRUE(folderPath->HasClass("prompt-file-item-path"));
    EXPECT_EQ(folderPath->GetResolvedStyle().Visual.TextOverflow, TextOverflowMode::EllipsisMiddle);
    const UIElement* fileDetail = ItemLabel(Item(0), "prompt-file-item-detail");
    EXPECT_EQ(fileDetail->GetResolvedStyle().Visual.TextOverflow, TextOverflowMode::Ellipsis);
    EXPECT_EQ(Text(Item(3), "prompt-file-item-detail").rfind("4 x 4, ", 0), 0u)
        << "the picture says it is an image; the line gives its size: " << Text(Item(3), "prompt-file-item-detail");
    EXPECT_EQ(Text(Item(4), "prompt-file-item-detail"), "files") << "the folder it is in";
    Editor::SetEditorAssetActions({});
}

// A type glyph is drawn in the box of a picture, as high as the item's two lines of text, not at 16 px
// inside it.
TEST_F(PromptFileStripTests, ATypeGlyphFillsTheBoxOfAPicture)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Editor::EditorAssetActions actions;
    actions.ShowThumbnail = [](UIElement&, const std::filesystem::path&, int) {};
    Editor::SetEditorAssetActions(actions);
    Add({Write("notes.md", "# Plan"), WritePng("shot.png")});
    ASSERT_TRUE(Settle());
    DrawFrame();
    Editor::SetEditorAssetActions({});
    ASSERT_TRUE(Icon(0).HasClass("asset-type-icon"));
    ASSERT_TRUE(Icon(1).HasClass("prompt-file-item-thumbnail"));
    EXPECT_NEAR(Icon(0).GetLayoutWidth(), Icon(1).GetLayoutWidth(), kLayoutTolerance);
    EXPECT_NEAR(Icon(0).GetLayoutHeight(), Icon(1).GetLayoutHeight(), kLayoutTolerance)
        << "the glyph's box is not the picture's box";
}

// The type glyphs are drawn in one gray, and their marks keep their room: the folder glyph, whose frame
// fills its width, is drawn narrower than the box; the text starts 8 px after the box; a picture's
// outline keeps clear of the item's border.
TEST_F(PromptFileStripTests, TheTypeGlyphsShareOneGrayAndKeepTheirRoom)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    // The page glyph's gray, --ui_icon_tint_standard (theme/tokens.css), on a white glyph.
    constexpr float kPageGray = 0xA2;
    // The glyphs' own colors, green channel: the stroke of Icons/folder.svg (#DADADA) and the fill of
    // Icons/sceneicon.svg (#C9C8C8).
    constexpr float kFolderStroke = 0xDA;
    constexpr float kSceneFill = 0xC8;
    // The folder glyph's width (PromptFileItem.css, --prompt_file_folder_glyph).
    constexpr float kFolderGlyphPx = 28.0f;
    // The room between the box and the text, and between the item's border and a picture's outline.
    constexpr float kTextGapPx = 8.0f;
    constexpr float kOutlineInsetPx = 4.0f;
    constexpr float kItemBorderPx = 1.0f;
    constexpr float kGrayTolerance = 1.0f;
    Editor::EditorAssetActions actions;
    actions.ShowThumbnail = [](UIElement&, const std::filesystem::path&, int) {};
    Editor::SetEditorAssetActions(actions);
    std::filesystem::create_directories(m_Root / "files" / "maps");
    Add({Write("north.scene", "{}"), m_Root / "files" / "maps", WritePng("shot.png")});
    ASSERT_TRUE(Settle());
    DrawFrame();
    Editor::SetEditorAssetActions({});
    ASSERT_EQ(Strip->GetChildren().size(), 3u);
    ASSERT_TRUE(Icon(0).HasClass("icon-scene"));
    ASSERT_TRUE(Icon(1).HasClass("icon-folder"));

    const auto drawnGray = [](const UIElement& icon, float glyphColor)
    {
        const uint32_t tint = icon.GetResolvedStyle().Visual.BackgroundImage.Tint;
        return static_cast<float>((tint >> 8) & 0xFFu) * glyphColor / 255.0f;
    };
    EXPECT_NEAR(drawnGray(Icon(0), kSceneFill), kPageGray, kGrayTolerance) << "the scene glyph's gray";
    EXPECT_NEAR(drawnGray(Icon(1), kFolderStroke), kPageGray, kGrayTolerance) << "the folder glyph's gray";
    EXPECT_NEAR(Icon(1).GetResolvedStyle().Visual.BackgroundImage.SizeX, kFolderGlyphPx, kLayoutTolerance);

    for (size_t index = 0; index < Strip->GetChildren().size(); ++index)
    {
        const UIElement& icon = Icon(index);
        const float textLeft = ItemLabel(Item(index), "prompt-file-item-name")->GetLayoutX();
        EXPECT_NEAR(textLeft - (icon.GetLayoutX() + icon.GetLayoutWidth()), kTextGapPx, kLayoutTolerance)
            << "item " << index;
    }
    EXPECT_NEAR(Icon(2).GetLayoutY() - Item(2).GetLayoutY() - kItemBorderPx, kOutlineInsetPx, kLayoutTolerance)
        << "the picture's outline against the item's border";
}

// An image's box shows the call row's wait mark until the thumbnail service brings the picture, then the
// picture. When the service says that no picture comes, the box shows the image's type glyph. The stand-in
// service never answers, so each item stays in its wait state; the test then does to the box what the
// service does when the picture comes or when it fails (ElementThumbnails.cpp).
TEST_F(PromptFileStripTests, AnImageShowsTheWaitMarkThenItsPictureOrItsTypeGlyph)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Editor::EditorAssetActions actions;
    actions.ShowThumbnail = [](UIElement&, const std::filesystem::path&, int) {};
    Editor::SetEditorAssetActions(actions);
    Add({WritePng("ready.png"), WritePng("failed.png")});
    ASSERT_TRUE(Settle());
    DrawFrame();
    Editor::SetEditorAssetActions({});
    ASSERT_EQ(Strip->GetChildren().size(), 2u);
    UIElement& ready = Icon(0);
    UIElement& failed = Icon(1);

    for (const UIElement* box : {&ready, &failed})
    {
        EXPECT_TRUE(box->HasClass(Editor::kThumbnailPendingClass));
        const BackgroundImageSource& waiting = box->GetResolvedStyle().Visual.BackgroundImage.Source;
        EXPECT_EQ(waiting.SourceAlias, "editor");
        EXPECT_EQ(waiting.Value, "Icons/timer.svg") << "the wait mark of the call row's asset tile";
        EXPECT_EQ(box->GetResolvedStyle().Visual.BackgroundImage.SizeMode, BackgroundSizeMode::Contain)
            << "the wait mark fits the box, as the type glyphs do";
    }

    const std::string picture = (m_Root / "files" / "ready.png").generic_string();
    Editor::ApplyThumbnailImage(ready, picture);
    ready.RemoveClass(Editor::kThumbnailPendingClass);
    failed.RemoveClass(Editor::kThumbnailPendingClass);
    failed.AddClass(Editor::kThumbnailUnavailableClass);
    DrawFrame();

    EXPECT_EQ(ready.GetResolvedStyle().Visual.BackgroundImage.Source.Value, picture) << "the picture";
    const BackgroundImageSource& glyph = failed.GetResolvedStyle().Visual.BackgroundImage.Source;
    EXPECT_EQ(glyph.SourceAlias, "editor");
    EXPECT_EQ(glyph.Value, "Icons/image.svg") << "no picture came: the image's type glyph";
    EXPECT_EQ(failed.GetResolvedStyle().Layout.BorderWidth.Top, 0.0f) << "a bare glyph, with no picture's outline";
    EXPECT_GT(ready.GetResolvedStyle().Layout.BorderWidth.Top, 0.0f) << "a picture keeps its outline";
}

// A GIF is an image that the prompt sends, but the engine does not read it as a texture, so the editor has
// no picture of it to draw. Its item shows the image glyph and never asks the thumbnail service, whose
// answer would leave the item blank.
TEST_F(PromptFileStripTests, AGifShowsTheImageGlyphAndAsksForNoThumbnail)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    std::vector<std::filesystem::path> asked;
    Editor::EditorAssetActions actions;
    actions.ShowThumbnail = [&asked](UIElement&, const std::filesystem::path& path, int) { asked.push_back(path); };
    Editor::SetEditorAssetActions(actions);
    // A GIF's signature and its logical screen descriptor: 32 x 16, no frame.
    const std::string gif = std::string("GIF89a") + std::string("\x20\x00\x10\x00", 4) + std::string(3, '\0');
    Add({Write("walk.gif", gif)});
    ASSERT_TRUE(Settle());
    Editor::SetEditorAssetActions({});
    ASSERT_EQ(Strip->Files().size(), 1u);
    ASSERT_EQ(Strip->Files()[0].Kind, PromptFileKind::Image);
    EXPECT_TRUE(Icon(0).HasClass("asset-type-icon"));
    EXPECT_TRUE(Icon(0).HasClass("icon-texture")) << "the image glyph";
    EXPECT_FALSE(Icon(0).HasClass("prompt-file-item-thumbnail"));
    EXPECT_TRUE(asked.empty()) << "a GIF asked the thumbnail service";
}

// An image pasted from the clipboard joins the strip as a picked image does: named for the paste, with its
// extent and size, its own picture, and no path that could reach the model.
TEST_F(PromptFileStripTests, APastedImageJoinsTheStripWithItsNameItsSizeAndItsPicture)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    std::vector<std::filesystem::path> asked;
    Editor::EditorAssetActions actions;
    actions.ShowThumbnail = [&asked](UIElement&, const std::filesystem::path& path, int) { asked.push_back(path); };
    Editor::SetEditorAssetActions(actions);
    // Wider than a thumbnail, so that the picture is a scaled copy and the model's bytes are not.
    const std::vector<uint8_t> png = CopiedPng(kWideSide, kWideSide / 2);
    CopyPng(png);

    ASSERT_TRUE(Strip->PasteImage());
    EXPECT_EQ(ClipboardLimit, PromptFiles::kMaxClipboardImageBytes);
    ASSERT_EQ(Strip->GetChildren().size(), 1u);
    EXPECT_EQ(Text(Item(0), "prompt-file-item-detail"), "Reading...");
    ASSERT_TRUE(Settle());

    const std::vector<PromptFile> files = Strip->Files();
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].Name, "Pasted image 1.png");
    EXPECT_TRUE(files[0].BlockPath.empty()) << "a pasted image has no path for the model";
    EXPECT_EQ(files[0].Kind, PromptFileKind::Image);
    EXPECT_EQ(files[0].MediaType, "image/png");
    EXPECT_EQ(files[0].Width, kWideSide);
    EXPECT_EQ(files[0].Height, kWideSide / 2);
    EXPECT_EQ(files[0].Bytes, std::string(png.begin(), png.end())) << "a PNG is sent as it was copied";
    EXPECT_EQ(Text(Item(0), "prompt-file-item-name"), "Pasted image 1.png");
    EXPECT_EQ(Text(Item(0), "prompt-file-item-detail"),
              std::to_string(kWideSide) + " x " + std::to_string(kWideSide / 2) + ", " + FormatByteSize(png.size()));
    EXPECT_TRUE(Icon(0).HasClass("prompt-file-item-thumbnail"));
    EXPECT_TRUE(Status.empty()) << Status;

    ASSERT_FALSE(asked.empty()) << "the item asked for its picture";
    const std::filesystem::path picture = asked.back();
    EXPECT_EQ(picture.parent_path(), PasteFolder());
    // No larger than the thumbnail service's tile, so that the service shows the file and writes no copy.
    const Image::ImageHeader pictureHeader = Image::ReadImageHeader(picture);
    ASSERT_TRUE(pictureHeader.Valid);
    EXPECT_EQ(std::max(pictureHeader.Width, pictureHeader.Height),
              static_cast<uint32_t>(TextureThumbnailHandler::kThumbLongEdge));
    EXPECT_EQ(pictureHeader.Width, 2 * pictureHeader.Height) << "the picture keeps the image's aspect";

    ASSERT_TRUE(Strip->PasteImage());
    ASSERT_TRUE(Settle());
    Editor::SetEditorAssetActions({});
    ASSERT_EQ(Strip->Files().size(), 2u);
    EXPECT_EQ(Strip->Files()[1].Name, "Pasted image 2.png") << "each paste is a new image";
}

// With no image on the clipboard a paste adds nothing and gives the key back to the text area. A clipboard
// image that cannot join the prompt adds nothing and says why, with the fix.
TEST_F(PromptFileStripTests, APasteWithNoImageAddsNothingAndARefusedImageSaysWhy)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    Clipboard = {};
    EXPECT_FALSE(Strip->PasteImage()) << "the paste stays the text area's";
    EXPECT_TRUE(Strip->GetChildren().empty());
    EXPECT_TRUE(Status.empty()) << Status;

    Clipboard = {Platform::ClipboardImageStatus::NotSupported, {}};
    EXPECT_TRUE(Strip->PasteImage());
    EXPECT_NE(Status.find("the editor pastes images only on Windows. Save the image as a file, then add it with +"),
              std::string::npos)
        << Status;

    Clipboard = {Platform::ClipboardImageStatus::TooLarge, {}};
    EXPECT_TRUE(Strip->PasteImage());
    EXPECT_NE(Status.find("larger than " + FormatByteSize(PromptFiles::kMaxClipboardImageBytes) +
                          ", the most a paste reads. Copy a smaller image"),
              std::string::npos)
        << Status;

    Clipboard = {Platform::ClipboardImageStatus::Unreadable, {}};
    EXPECT_TRUE(Strip->PasteImage());
    EXPECT_NE(Status.find("in a form the editor does not read"), std::string::npos) << Status;
    EXPECT_TRUE(Strip->GetChildren().empty());

    CopyPng({0x89, 'P', 'N', 'G'});
    ASSERT_TRUE(Strip->PasteImage());
    ASSERT_TRUE(Settle());
    EXPECT_TRUE(Strip->GetChildren().empty()) << "an image that does not read leaves the strip";
    EXPECT_NE(Status.find("The image on the clipboard could not be read"), std::string::npos) << Status;
    EXPECT_EQ(FilesIn(PasteFolder()), 0u) << "a refused paste leaves no picture";
}

TEST_F(PromptFileStripTests, APasteIntoAFullPromptIsRefusedByTheFileLimit)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    std::vector<std::filesystem::path> paths;
    for (size_t index = 0; index < PromptFiles::kMaxFiles; ++index)
        paths.push_back(Write("file-" + std::to_string(index) + ".txt", "a"));
    Add(paths);
    ASSERT_TRUE(Settle());
    CopyPng(CopiedPng());
    EXPECT_TRUE(Strip->PasteImage());
    EXPECT_EQ(Strip->GetChildren().size(), PromptFiles::kMaxFiles);
    EXPECT_NE(Status.find("Pasted image 1.png was not added: a prompt holds at most " +
                          std::to_string(PromptFiles::kMaxFiles) + " files and folders"),
              std::string::npos)
        << Status;
}

// The picture of a pasted image is the strip's own file: it goes when its item goes or the prompt is sent.
TEST_F(PromptFileStripTests, RemovingOrSendingAPastedImageDeletesItsPicture)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    CopyPng(CopiedPng());
    ASSERT_TRUE(Strip->PasteImage());
    ASSERT_TRUE(Strip->PasteImage());
    ASSERT_TRUE(Settle());
    ASSERT_EQ(FilesIn(PasteFolder()), 2u);

    RemoveButton(0)->TriggerClick();
    Ui().Update(0.0f, /*interactive=*/false);
    ASSERT_EQ(Strip->Files().size(), 1u);
    EXPECT_EQ(Strip->Files()[0].Name, "Pasted image 2.png");
    EXPECT_EQ(FilesIn(PasteFolder()), 1u);

    Strip->Clear();
    EXPECT_EQ(FilesIn(PasteFolder()), 0u);
}

// The prompt's paste shortcut pastes text as any text area does; only a paste while the clipboard holds no
// text reaches the hook that adds the clipboard's image.
TEST_F(PromptFileStripTests, APasteOfTextStaysTextAndAPasteWithoutTextGoesToTheHook)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    UITesting::FixedScalePlatform platform(1.0f);
    Ui().SetPlatform(&platform);
    auto area = std::make_unique<PromptTextArea>();
    PromptTextArea* input = area.get();
    Pane->AddChild(std::move(area));
    int hooked = 0;
    input->SetOnPasteWithoutText(
        [&hooked]()
        {
            ++hooked;
            return true;
        });
    Ui().Update(0.0f, /*interactive=*/false);
    Ui().FocusElement(input);

    platform.SetClipboardText("north road");
    Ui().OnKey(Input::kKeyCode_V, 1, Input::kModControl);
    EXPECT_EQ(input->GetValue(), "north road");
    EXPECT_EQ(hooked, 0) << "a paste of text is the text area's";

    platform.SetClipboardText("");
    Ui().OnKey(Input::kKeyCode_V, 1, Input::kModControl);
    EXPECT_EQ(hooked, 1);
    EXPECT_EQ(input->GetValue(), "north road");
    Ui().SetPlatform(nullptr);
}

// Rebuilding the strip past three rows narrows it for its vertical scroll bar and settles every item's
// size, the scroller's cap, the scroll bar and the scroll position in the first layout update.
TEST_F(PromptFileStripTests, RebuiltItemsReachTheirFinalSizeAndScrollToNewestInOneUpdate)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";

    // Prime the scroller's vertical scroll bar once (shown, then hidden after Clear + 2 items), as
    // happens after an earlier scrolled prompt is sent and the user starts attaching files again.
    std::vector<std::filesystem::path> primer;
    primer.reserve(PromptFiles::kMaxFiles);
    for (size_t index = 0; index < PromptFiles::kMaxFiles; ++index)
        primer.push_back(Write("file-" + std::to_string(index) + ".txt", "text"));
    Add(primer);
    ASSERT_TRUE(Settle());
    ASSERT_NE(Scroll->GetVerticalScrollbar()->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);
    const float scrollbarWidth = Scroll->GetVerticalScrollbar()->GetLayoutWidth();
    ASSERT_GT(scrollbarWidth, 0.0f);

    Strip->Clear();
    Ui().Update(0.0f, /*interactive=*/false);
    Add({primer[0], primer[1]});
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Scroll->GetVerticalScrollbar()->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);

    // Add enough files to cross the three-row cap (while staying under kPaneHeight before capping) so
    // the first update lays out the rebuilt strip, applies the cap, unhides the bar and scrolls to the end.
    std::vector<std::filesystem::path> more(primer.begin() + 2, primer.begin() + 14);
    ASSERT_TRUE(HoldReads());
    Add(more);
    Ui().Update(0.0f, /*interactive=*/false);

    const float firstStripWidth = Strip->GetLayoutWidth();
    const float firstStripHeight = Strip->GetLayoutHeight();
    const float firstScrollHeight = Scroll->GetLayoutHeight();
    const float firstScrollY = Scroll->GetScrollY();
    struct ItemSize
    {
        float Width;
        float Height;
    };
    std::vector<ItemSize> firstItemSizes;
    firstItemSizes.reserve(Strip->GetChildren().size());
    for (const auto& child : Strip->GetChildren())
        firstItemSizes.push_back({child->GetLayoutWidth(), child->GetLayoutHeight()});

    EXPECT_NE(Scroll->GetVerticalScrollbar()->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None)
        << "the vertical scroll bar shows in the first layout";
    EXPECT_TRUE(NewestItemInView()) << "newest item out of view after first update (scrollY=" << firstScrollY
                                    << ", contentH=" << firstStripHeight << ", vpH=" << Scroll->GetViewportHeight()
                                    << ")";

    Ui().Update(0.0f, /*interactive=*/false);
    EXPECT_NEAR(firstStripWidth, Strip->GetLayoutWidth(), kLayoutTolerance)
        << "strip width changed on the second update";
    EXPECT_NEAR(firstStripHeight, Strip->GetLayoutHeight(), kLayoutTolerance)
        << "strip height changed on the second update";
    EXPECT_NEAR(firstScrollHeight, Scroll->GetLayoutHeight(), kLayoutTolerance)
        << "scroller height changed on the second update";
    EXPECT_NEAR(firstScrollY, Scroll->GetScrollY(), kLayoutTolerance)
        << "scroll position changed on the second update";
    ASSERT_EQ(firstItemSizes.size(), Strip->GetChildren().size());
    for (size_t index = 0; index < firstItemSizes.size(); ++index)
    {
        const UIElement& item = *Strip->GetChildren()[index];
        EXPECT_NEAR(firstItemSizes[index].Width, item.GetLayoutWidth(), kLayoutTolerance)
            << "item " << index << " width";
        EXPECT_NEAR(firstItemSizes[index].Height, item.GetLayoutHeight(), kLayoutTolerance)
            << "item " << index << " height";
    }

    // Releasing the reads lets all items rebuild with their file details; the newest item stays in view.
    ReleaseReads();
    ASSERT_TRUE(Settle());
    EXPECT_TRUE(NewestItemInView()) << "newest item out of view after reads settle (scrollY=" << Scroll->GetScrollY()
                                    << ", contentH=" << Strip->GetLayoutHeight()
                                    << ", vpH=" << Scroll->GetViewportHeight() << ")";

    // When reads finish before the first layout and the vertical scroll bar narrows the strip enough
    // to re-wrap rows, OnPostLayout must keep following until the bar is visible and scroll to the end.
    Strip->Clear();
    constexpr float kProbePaneWidth = 900.0f;
    Pane->Style().Set(Style::Width, StyleLength::Px(kProbePaneWidth));
    Ui().SetLayoutSizeOverride(static_cast<uint32_t>(kProbePaneWidth), static_cast<uint32_t>(kPaneHeight));
    Ui().Update(0.0f, /*interactive=*/false);
    std::vector<std::filesystem::path> wrapBatch;
    wrapBatch.reserve(12);
    for (size_t index = 0; index < 12; ++index)
        wrapBatch.push_back(Write("sample-" + std::to_string(10 + index) + ".txt", "text"));
    Add({wrapBatch[0], wrapBatch[1]});
    ASSERT_TRUE(Settle());
    ASSERT_NEAR(Item(0).GetLayoutY(), Item(1).GetLayoutY(), kLayoutTolerance)
        << "probe pane must keep two items on one row to measure their gap";
    const float sampleWidth = std::max(Item(0).GetLayoutWidth(), Item(1).GetLayoutWidth());
    const float outerOverhead = kProbePaneWidth - Strip->GetLayoutWidth();
    const float stripInset = 2.0f * (Item(0).GetLayoutX() - Strip->GetLayoutX());
    const float itemGap = Item(1).GetLayoutX() - (Item(0).GetLayoutX() + Item(0).GetLayoutWidth());
    ASSERT_GT(stripInset, 0.0f);
    ASSERT_GT(itemGap, 0.0f);
    // Size the pane so three items fit on one row before the scroll bar appears and wrap to two per row after.
    const float beforeBarSlack = 0.5f * scrollbarWidth;
    const float targetPaneWidth = outerOverhead + stripInset + 3.0f * sampleWidth + 2.0f * itemGap + beforeBarSlack;
    Strip->Clear();
    Pane->Style().Set(Style::Width, StyleLength::Px(targetPaneWidth));
    Ui().SetLayoutSizeOverride(static_cast<uint32_t>(std::ceil(targetPaneWidth)), static_cast<uint32_t>(kPaneHeight));
    Ui().Update(0.0f, /*interactive=*/false);

    // Confirm three items fit on one row without the vertical scroll bar at targetPaneWidth.
    Add({wrapBatch[0], wrapBatch[1], wrapBatch[2]});
    ASSERT_TRUE(Settle());
    ASSERT_EQ(Scroll->GetVerticalScrollbar()->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);
    ASSERT_EQ(Rows().size(), 1u) << "three items must fit on one row before the vertical scroll bar appears";
    const float stripWidthBefore = Strip->GetLayoutWidth();

    Strip->Clear();
    Ui().Update(0.0f, /*interactive=*/false);
    Add(wrapBatch);
    ASSERT_TRUE(WaitForWorkerIdle());
    Ui().Update(0.0f, /*interactive=*/false);
    ASSERT_FALSE(Strip->IsLoading());
    EXPECT_NE(Scroll->GetVerticalScrollbar()->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);
    EXPECT_LT(Strip->GetLayoutWidth(), stripWidthBefore - kLayoutTolerance)
        << "vertical scroll bar must narrow the strip from " << stripWidthBefore;
    EXPECT_GT(Rows().size(), 4u) << "narrowed strip must re-wrap 12 items past 4 rows";
    EXPECT_TRUE(NewestItemInView()) << "newest item out of view after re-wrap on first update (scrollY="
                                    << Scroll->GetScrollY() << ", contentH=" << Strip->GetLayoutHeight()
                                    << ", vpH=" << Scroll->GetViewportHeight() << ")";
}

// Clearing a scrolled strip resets its scroller's row cap so a later single long file takes the full row
// width on its first layout without waiting a frame for the scroll bar or stale cap to clear.
TEST_F(PromptFileStripTests, ClearResetsTheScrollerCapAndNextSingleItemTakesFullRowInOneUpdate)
{
    if (!HasDevice())
        GTEST_SKIP() << "No headless device";
    std::vector<std::filesystem::path> batch;
    for (size_t index = 0; index < PromptFiles::kMaxFiles; ++index)
        batch.push_back(Write("file-" + std::to_string(index) + ".txt", "text"));
    Add(batch);
    ASSERT_TRUE(Settle());
    ASSERT_TRUE(Scroll->Style().Has(Style::MaxHeight.id));

    Strip->Clear();
    EXPECT_FALSE(Scroll->Style().Has(Style::MaxHeight.id)) << "Clear resets the scroller's row cap";
    Ui().Update(0.0f, /*interactive=*/false);

    ASSERT_TRUE(HoldReads());
    Add({Write("harbor-approach-at-dusk-from-the-northern-reaches-with-the-lighthouse-notes.md", "text")});
    Ui().Update(0.0f, /*interactive=*/false);
    const float firstItemWidth = Item(0).GetLayoutWidth();
    const float firstStripWidth = Strip->GetLayoutWidth();
    EXPECT_EQ(Scroll->GetVerticalScrollbar()->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None);

    Ui().Update(0.0f, /*interactive=*/false);
    EXPECT_NEAR(firstStripWidth, Strip->GetLayoutWidth(), kLayoutTolerance);
    EXPECT_NEAR(firstItemWidth, Item(0).GetLayoutWidth(), kLayoutTolerance);
    ReleaseReads();
}
