// The Mark-ups panel bound to its shipped layout: the header's Show All and Hide All act on the rows'
// eyes, so they show on the Mark-ups tab and not on the Activity tab, whose rows have no eye.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "EditorChangeNotifications.h"
#include "Markups/MarkupEditorBridge.h"
#include "Markups/MarkupsPanel.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UiDispatcher.h"
#include "UI/UIManager.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>

namespace GameEngine::Editor
{
namespace
{

const std::filesystem::path kLayoutRelative = std::filesystem::path("UI") / "panels" / "MarkupsPanel.uxml";

bool WaitUntil(const std::function<bool()>& condition)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// The panel resolves its layout through the editor source. The headless engine mounts none, so the
// suite mounts a copy of the staged layout and removes it at the end.
class MarkupsPanelLayoutTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        s_Root = TestUtils::MakeUniqueTempDirectory("MarkupsPanelLayoutTests");
        std::filesystem::create_directories((s_Root / kLayoutRelative).parent_path());
        std::filesystem::copy_file(TestPaths::ExecutableDirectory() / "Assets" / kLayoutRelative,
                                   s_Root / kLayoutRelative);

        AssetSourceDesc source{};
        source.Alias = std::string(kAssetSourceAliasEditor);
        source.Root = s_Root;
        source.RegisterFileWatcher = false;
        ASSERT_TRUE(Assets().RegisterSource(source)) << "the editor source alias was already mounted";
        Assets().WaitForStartupScan(kAssetSourceAliasEditor);
    }

    static void TearDownTestSuite()
    {
        bool removed = false;
        if (Assets().BeginUnregisterSource(kAssetSourceAliasEditor, [&removed](bool) { removed = true; }))
        {
            EXPECT_TRUE(WaitUntil(
                [&removed]
                {
                    Assets().Update();
                    return removed;
                }));
        }
        std::error_code ignored;
        std::filesystem::remove_all(s_Root, ignored);
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    // The panel as the root of `manager`, bound to its layout: null when the bind did not finish.
    MarkupsPanel* Show(UIManager& manager)
    {
        auto owned = std::make_unique<MarkupsPanel>(*m_Bridge);
        MarkupsPanel* panel = owned.get();
        manager.SetRoot(std::move(owned));
        UILayoutAccess::SetLastLayoutRect(*panel, 0.0f, 0.0f, 600.0f, 400.0f);
        panel->OnPostLayout();
        const bool bound = WaitUntil(
            [&manager, panel]
            {
                manager.GetDispatcher()->Drain();
                const UIElement* showAll = panel->FindById("MarkupsShowAll"_sid);
                return showAll && !showAll->GetTooltip().empty() && manager.GetDispatcher()->PendingCount() == 0;
            });
        return bound ? panel : nullptr;
    }

    static inline std::filesystem::path s_Root;
    EditorChangeNotifications m_Notifications;
    // The header needs no mark-up, so the suite leaves the mark-up service as the process has it.
    std::unique_ptr<MarkupEditorBridge> m_Bridge = std::make_unique<MarkupEditorBridge>(
        m_Notifications, []() { return int64{1000}; }, []() { return std::optional<std::filesystem::path>{}; });
};

TEST_F(MarkupsPanelLayoutTests, ShowAllAndHideAllShowOnTheMarkupsTabOnly)
{
    UIManager manager{nullptr, &Assets()};
    MarkupsPanel* panel = Show(manager);
    ASSERT_NE(panel, nullptr) << "the panel did not bind its layout";
    UIElement* showAll = panel->FindById("MarkupsShowAll"_sid);
    UIElement* hideAll = panel->FindById("MarkupsHideAll"_sid);
    ASSERT_NE(showAll, nullptr);
    ASSERT_NE(hideAll, nullptr);
    EXPECT_FALSE(showAll->HasClass("hidden"));
    EXPECT_FALSE(hideAll->HasClass("hidden"));

    panel->ShowTab(MarkupsPanel::Tab::Activity);
    EXPECT_TRUE(showAll->HasClass("hidden")) << "Show All stays on the Activity tab, whose rows have no eye";
    EXPECT_TRUE(hideAll->HasClass("hidden")) << "Hide All stays on the Activity tab, whose rows have no eye";

    panel->ShowTab(MarkupsPanel::Tab::Markups);
    EXPECT_FALSE(showAll->HasClass("hidden"));
    EXPECT_FALSE(hideAll->HasClass("hidden"));
}

} // namespace
} // namespace GameEngine::Editor
