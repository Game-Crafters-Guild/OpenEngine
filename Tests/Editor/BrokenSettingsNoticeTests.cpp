// What the user sees while a settings file waits for a repair, and the question before a quit loses a change.

#include "Editor/Settings/BrokenSettingsNotice.h"

#include "Editor/Settings/SettingsFiles.h"
#include "Editor/Settings/SettingsStore.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "SceneViewNoticeRecorder.h"
#include "TestTempDir.h"
#include "UI/UIElement.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace fs = std::filesystem;
namespace SettingsFiles = GameEngine::Editor::SettingsFiles;
namespace TestStubs = GameEngine::Editor::TestStubs;
using GameEngine::Editor::SettingsStore;
using nlohmann::json;

namespace
{

constexpr fs::perms kWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
constexpr const char* kConflicted = "{\n<<<<<<< HEAD\n  \"tags\": [\"Boss\"]\n=======\n  \"tags\": [\"Loot\"]\n"
                                    ">>>>>>> theirs\n}\n";

class BrokenSettingsNoticeTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        SettingsFiles::ForgetBroken(); // of the tests before
        m_Dir = GameEngine::TestUtils::MakeUniqueTempDirectory("BrokenSettingsNoticeTests");
        fs::create_directories(m_Dir);
        m_File = m_Dir / "ProjectSettings.json";
        Write(kConflicted);
        SettingsStore store(m_File);
        ASSERT_TRUE(store.Load());
    }

    void TearDown() override
    {
        SettingsFiles::ForgetBroken();
        LookAgain();
        std::error_code error;
        fs::remove_all(m_Dir, error);
    }

    void Write(const std::string& text) const { std::ofstream(m_File, std::ios::binary | std::ios::trunc) << text; }
    static std::string ReadText(const fs::path& file)
    {
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }

    void Change() const
    {
        SettingsStore store(m_File);
        ASSERT_TRUE(store.Load());
        store.SetBool("toolbar", true);
        ASSERT_TRUE(store.Save());
    }

    void LookAgain() { m_Notice.Update(m_Now += std::chrono::seconds{2}); }

    // The texts of a save. A null root is a save that can ask nobody.
    std::vector<std::string> Save(GameEngine::UIElement* questionRoot)
    {
        std::vector<std::string> texts{"the save did not end"};
        m_Notice.SaveUnsavedDocuments(questionRoot, [&texts](std::vector<std::string> notInTheirFiles)
                                      { texts = std::move(notInTheirFiles); });
        return texts;
    }

    fs::path m_Dir;
    fs::path m_File;
    GameEngine::Editor::EditorChangeNotifications m_Notifications;
    GameEngine::Editor::BrokenSettingsNotice m_Notice{m_Notifications};
    std::chrono::steady_clock::time_point m_Now{std::chrono::hours{1}};
};

TEST_F(BrokenSettingsNoticeTests, TheNoticeStaysUntilTheFileIsRepaired)
{
    LookAgain();
    const TestStubs::RecordedStandingNotice& notice = TestStubs::StandingBrokenSettingsNotice();
    EXPECT_TRUE(notice.Text.starts_with("Delete the merge markers in ProjectSettings.json, from line 2 on"))
        << notice.Text;
    EXPECT_EQ(notice.First.Label, "Open the File");
    EXPECT_EQ(notice.Second.Label, "Start with Default Settings");

    Write("{ \"tags\": [\"Loot\"] }");
    LookAgain();
    EXPECT_TRUE(notice.Text.empty());
}

TEST_F(BrokenSettingsNoticeTests, StartWithDefaultSettingsNamesTheOldFile)
{
    LookAgain();
    TestStubs::StandingBrokenSettingsNotice().Second.OnInvoke();
    EXPECT_EQ(TestStubs::LastSceneViewNotice(), "ProjectSettings.json is new, with the default settings. The old file "
                                                "is now ProjectSettings (Recovered).json.");
    EXPECT_EQ(ReadText(m_Dir / "ProjectSettings (Recovered).json"), kConflicted);
    EXPECT_EQ(json::parse(ReadText(m_File)), json({{"schemaVersion", 1}}));
    LookAgain();
    EXPECT_TRUE(TestStubs::StandingBrokenSettingsNotice().Text.empty());
}

TEST_F(BrokenSettingsNoticeTests, AChangeThatTheRepairedFileDoesNotTakeIsShown)
{
    SettingsStore store(m_File);
    ASSERT_TRUE(store.Load());
    store.SetJson("tags", json::array({"Boss", "Red"}));
    ASSERT_TRUE(store.Save());
    Write("{ \"tags\": [\"Loot\"] }");
    LookAgain();
    EXPECT_NE(TestStubs::LastSceneViewNotice().find("'tags'"), std::string::npos) << TestStubs::LastSceneViewNotice();
}

// A broken file without a change has nothing to lose, so the editor closes without a question.
TEST_F(BrokenSettingsNoticeTests, OnlyAChangeThatWaitsAsksBeforeAQuit)
{
    LookAgain();
    EXPECT_TRUE(m_Notice.UnsavedDocumentNames().empty());
    Change();
    EXPECT_EQ(m_Notice.UnsavedDocumentNames(), std::vector<std::string>{"ProjectSettings.json"});

    GameEngine::UIElement root;
    const std::vector<std::string> texts = Save(&root);
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_TRUE(texts[0].starts_with("Delete the merge markers in ProjectSettings.json")) << texts[0];
    EXPECT_EQ(m_Notice.UnsavedDocumentNames().size(), 1u) << "the question comes again";

    Write("{ \"tags\": [\"Loot\"] }");
    EXPECT_TRUE(Save(&root).empty());
    EXPECT_TRUE(m_Notice.UnsavedDocumentNames().empty());
    EXPECT_EQ(json::parse(ReadText(m_File)),
              json({{"schemaVersion", 1}, {"tags", json::array({"Loot"})}, {"toolbar", true}}));
}

// The corrected file is read-only: the change waits, and the person makes the file writable and tries again.
TEST_F(BrokenSettingsNoticeTests, ACorrectedFileThatCannotBeWrittenOffersAnotherTry)
{
    Change();
    Write("{ \"tags\": [\"Loot\"] }");
    fs::permissions(m_File, kWrite, fs::perm_options::remove);
    LookAgain();
    const TestStubs::RecordedStandingNotice& notice = TestStubs::StandingBrokenSettingsNotice();
    EXPECT_TRUE(notice.Text.starts_with("Make ProjectSettings.json and its folder writable")) << notice.Text;
    EXPECT_EQ(notice.First.Label, "Try Again");
    EXPECT_TRUE(notice.Second.Label.empty());

    GameEngine::UIElement root;
    ASSERT_EQ(Save(&root).size(), 1u);
    EXPECT_EQ(m_Notice.UnsavedDocumentNames().size(), 1u) << "the question comes again";
    const std::vector<std::string> texts = Save(nullptr);
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_NE(texts[0].find("Make the first file writable"), std::string::npos) << texts[0];
    EXPECT_EQ(json::parse(ReadText(m_Dir / "ProjectSettings (Recovered).json")),
              json({{"schemaVersion", 1}, {"toolbar", true}}));

    Change();
    fs::permissions(m_File, kWrite, fs::perm_options::add);
    notice.First.OnInvoke();
    EXPECT_EQ(json::parse(ReadText(m_File))["toolbar"], true);
    LookAgain();
    EXPECT_TRUE(notice.Text.empty());
}

// Without an answer, the person who clicked in the dialog could think that the changes are saved.
TEST_F(BrokenSettingsNoticeTests, ATryThatIsRefusedAgainSaysSoAndOffersTheNextOne)
{
    Change();
    Write("{ \"tags\": [\"Loot\"] }");
    fs::permissions(m_File, kWrite, fs::perm_options::remove);
    const TestStubs::ScopedSceneViewOnScreen noSceneView(false);
    int dialogs = 0;
    GameEngine::Editor::SetSceneViewNoticeDialog([&dialogs](const auto&...) { ++dialogs; });
    LookAgain();
    LookAgain();
    EXPECT_EQ(dialogs, 1);

    TestStubs::StandingBrokenSettingsNotice().First.OnInvoke();
    EXPECT_EQ(TestStubs::LastSceneViewNotice(), "The changes are still not saved in ProjectSettings.json.");
    m_Notice.Update(m_Now); // the next frame
    EXPECT_EQ(dialogs, 2);

    fs::permissions(m_File, kWrite, fs::perm_options::add);
    TestStubs::StandingBrokenSettingsNotice().First.OnInvoke();
    LookAgain();
    EXPECT_EQ(dialogs, 2);
    EXPECT_TRUE(TestStubs::StandingBrokenSettingsNotice().Text.empty());
    GameEngine::Editor::SetSceneViewNoticeDialog({});
}

TEST_F(BrokenSettingsNoticeTests, ASaveThatCanAskNobodyWritesTheChangesIntoANewFile)
{
    Change();
    const std::vector<std::string> texts = Save(nullptr);
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_NE(texts[0].find("ProjectSettings (Recovered).json"), std::string::npos) << texts[0];
    EXPECT_EQ(json::parse(ReadText(m_Dir / "ProjectSettings (Recovered).json")),
              json({{"schemaVersion", 1}, {"toolbar", true}}));
    EXPECT_EQ(ReadText(m_File), kConflicted);
    EXPECT_TRUE(m_Notice.UnsavedDocumentNames().empty());
}

// The notice is about the file of the project that is gone. A change that waits still asks.
TEST_F(BrokenSettingsNoticeTests, AnotherProjectEndsTheNoticeWithoutAChange)
{
    LookAgain();
    Change();
    m_Notifications.NotifyProjectSwitched();
    LookAgain();
    EXPECT_FALSE(TestStubs::StandingBrokenSettingsNotice().Text.empty());

    m_Notice.DiscardUnsavedDocuments();
    LookAgain();
    EXPECT_TRUE(TestStubs::StandingBrokenSettingsNotice().Text.empty());

    SettingsStore store(m_File);
    ASSERT_TRUE(store.Load());
    m_Notifications.NotifyProjectSwitched();
    LookAgain();
    EXPECT_TRUE(TestStubs::StandingBrokenSettingsNotice().Text.empty());
}

} // namespace
