// A change to the project's .assetignore applies while the registry is open
// (AssetRegistry::ReloadProjectIgnoreRules), and a file that cannot be read or a line that
// gives no rule is reported (AssetIgnoreRules::LoadForAssetRoot).
#include <gtest/gtest.h>

#include "AssetCore/AssetIgnoreRules.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatchingService.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "HangGuard.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Assets/ParserRegistry.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "WatchedFileEvents.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace GameEngine;

namespace
{

using IgnoreFileEdit = AssetRegistry::IgnoreFileEdit;

// Only ends a wait for a result that never comes: the watcher's holds (debounce, delete hold, poll interval) are inside it.
constexpr std::chrono::milliseconds kWatcherDeadline = GameEngine::Tests::kHangGuard;

void WriteText(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

size_t CountLinesWith(const std::vector<std::string>& lines, const std::string& part)
{
    return static_cast<size_t>(std::count_if(lines.begin(), lines.end(),
                                             [&](const std::string& line) { return line.find(part) != std::string::npos; }));
}

bool WaitFor(const std::function<bool()>& predicate)
{
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < kWatcherDeadline)
    {
        if (predicate())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return predicate();
}

// Loads the rules of <root>/.assetignore with the given text, and the warnings that the load logs.
AssetIgnoreRules LoadWithWarnings(const std::string& prefix, const std::string& text, std::vector<std::string>& lines)
{
    const fs::path root = GameEngine::TestUtils::MakeUniqueTempDirectory(prefix);
    WriteText(root / ".assetignore", text);
    AssetIgnoreRules rules;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        rules = AssetIgnoreRules::LoadForAssetRoot(root);
        Logger::Log::Flush();
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return rules;
}

// Opens @p root as the project source of a new asset manager that watches its files.
// Returns null when the manager or the source does not open.
std::unique_ptr<AssetManager> OpenWatchedProject(const fs::path& root, FileSystem::FileReadQueue& readQueue)
{
    auto assets = std::make_unique<AssetManager>();
    if (!assets->Initialize(&readQueue))
        return nullptr;
    assets->SetHotReloadEnabled(true);
    AssetSourceDesc source;
    source.Alias = kAssetSourceAliasProject;
    source.Root = root;
    source.DerivedIdentity = true;
    source.RequiresScan = true;
    source.RegisterFileWatcher = true;
    if (!assets->RegisterSource(source))
        return nullptr;
    assets->WaitForStartupScan(kAssetSourceAliasProject);
    return assets;
}

// A project with one asset that a "Drafts/" rule matches and one it does not.
class AssetIgnoreFileReloadTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_assetignore_reload");
        WriteText(m_Root / "Keep" / "kept.png", "kept");
        WriteText(m_Root / "Drafts" / "draft.png", "draft");
    }

    void TearDown() override
    {
        m_Registry.Shutdown();
        std::error_code ec;
        fs::remove_all(m_Root, ec);
    }

    void Open()
    {
        ASSERT_TRUE(m_Parsers.Initialize());
        m_Registry.SetParserRegistry(&m_Parsers);
        ASSERT_TRUE(m_Registry.Initialize(m_Root, nullptr));
        m_Registry.ScanDirectory(m_Root, true);
        ASSERT_TRUE(m_Registry.IsAssetRegistered(m_Root / "Keep" / "kept.png"));
    }

    bool DraftIsRegistered() const { return m_Registry.IsAssetRegistered(m_Root / "Drafts" / "draft.png"); }

    fs::path m_Root;
    ParserRegistry m_Parsers;
    AssetRegistry m_Registry;
};

} // namespace

TEST_F(AssetIgnoreFileReloadTest, ARuleAddedWhileOpenRemovesTheMatchingAsset)
{
    Open();
    ASSERT_TRUE(DraftIsRegistered());

    WriteText(m_Root / ".assetignore", "Drafts/\n");
    m_Registry.ReloadProjectIgnoreRules(IgnoreFileEdit::Written);

    EXPECT_FALSE(DraftIsRegistered());
    EXPECT_TRUE(m_Registry.IsAssetRegistered(m_Root / "Keep" / "kept.png"));
}

TEST_F(AssetIgnoreFileReloadTest, ARuleRemovedWhileOpenBringsTheAssetBack)
{
    WriteText(m_Root / ".assetignore", "Drafts/\n");
    Open();
    ASSERT_FALSE(DraftIsRegistered());
    // A refused registration puts "Drafts" in the registry's ignored-folder cache. The reload must clear it.
    ASSERT_FALSE(m_Registry.RegisterAsset(m_Root / "Drafts" / "draft.png"));

    WriteText(m_Root / ".assetignore", "# no rules now\n");
    m_Registry.ReloadProjectIgnoreRules(IgnoreFileEdit::Written);

    EXPECT_TRUE(DraftIsRegistered());
}

TEST_F(AssetIgnoreFileReloadTest, ADeletedFileReturnsToTheBuiltInRules)
{
    WriteText(m_Root / ".assetignore", "Drafts/\n");
    Open();
    ASSERT_FALSE(DraftIsRegistered());

    fs::remove(m_Root / ".assetignore");
    m_Registry.ReloadProjectIgnoreRules(IgnoreFileEdit::Removed);

    EXPECT_TRUE(DraftIsRegistered());
    EXPECT_EQ(m_Registry.GetIgnoreRulesSnapshot().Signature(), AssetIgnoreRules::CreateDefault().Signature());
}

// A save that replaces the file can leave it missing for a moment; only its removal drops the rules.
TEST_F(AssetIgnoreFileReloadTest, AFileMissingAtAWriteKeepsTheRules)
{
    WriteText(m_Root / ".assetignore", "Drafts/\n");
    Open();
    ASSERT_FALSE(DraftIsRegistered());

    fs::remove(m_Root / ".assetignore");
    m_Registry.ReloadProjectIgnoreRules(IgnoreFileEdit::Written);

    EXPECT_FALSE(DraftIsRegistered());
    EXPECT_NE(m_Registry.GetIgnoreRulesSnapshot().Signature(), AssetIgnoreRules::CreateDefault().Signature());
}

// A folder at the file's path exists and fails every read, on every platform.
TEST_F(AssetIgnoreFileReloadTest, AnUnreadableFileAtAReloadKeepsTheRules)
{
    WriteText(m_Root / ".assetignore", "Drafts/\n");
    Open();
    ASSERT_FALSE(DraftIsRegistered());

    fs::remove(m_Root / ".assetignore");
    fs::create_directory(m_Root / ".assetignore");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        m_Registry.ReloadProjectIgnoreRules(IgnoreFileEdit::Written);
        Logger::Log::Flush();
    }

    EXPECT_FALSE(DraftIsRegistered());
    EXPECT_EQ(CountLinesWith(lines, "the current ignore rules stay"), 1u);
}

// A file that no rule hid and that is not registered yet (a save writes it now) waits for its own event.
TEST_F(AssetIgnoreFileReloadTest, AReloadRegistersNoFileThatNoRuleHid)
{
    Open();
    const fs::path unannounced = m_Root / "Keep" / "unannounced.png";
    WriteText(unannounced, "new");
    ASSERT_FALSE(m_Registry.IsAssetRegistered(unannounced));

    WriteText(m_Root / ".assetignore", "Drafts/\n");
    m_Registry.ReloadProjectIgnoreRules(IgnoreFileEdit::Written);

    EXPECT_FALSE(DraftIsRegistered());
    EXPECT_FALSE(m_Registry.IsAssetRegistered(unannounced));
}

TEST(AssetIgnoreFileReport, AnUnreadableFileIsReportedAndTheBuiltInRulesApply)
{
    const fs::path root = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_assetignore_unreadable");
    fs::create_directory(root / ".assetignore");

    std::vector<std::string> lines;
    AssetIgnoreRules rules;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        rules = AssetIgnoreRules::LoadForAssetRoot(root);
        Logger::Log::Flush();
    }
    std::error_code ec;
    fs::remove_all(root, ec);

    EXPECT_EQ(rules.Signature(), AssetIgnoreRules::CreateDefault().Signature());
    EXPECT_EQ(CountLinesWith(lines, "only the built-in ignore rules apply"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "Check that the file is a readable UTF-8 text file"), 1u);
    EXPECT_EQ(CountLinesWith(lines, ".assetignore"), 1u);
}

TEST(AssetIgnoreFileReport, ALineThatIsNoRuleIsReportedWithItsLineNumber)
{
    std::vector<std::string> lines;
    const AssetIgnoreRules rules = LoadWithWarnings("ge_assetignore_norule", "Drafts/\n/\n*.psd\n", lines);

    EXPECT_EQ(CountLinesWith(lines, "line 2"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "names no folder, file or extension"), 1u);
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("Drafts/a.png"));
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("Art/a.psd"));
}

TEST(AssetIgnoreFileReport, ALineThatIsNotUtf8IsReportedWithItsLineNumber)
{
    std::vector<std::string> lines;
    // "Caf\xE9" is "Café" in a Windows code page, not UTF-8.
    const AssetIgnoreRules rules = LoadWithWarnings("ge_assetignore_notutf8", "Drafts/\nCaf\xE9/\n*.psd\n", lines);

    EXPECT_EQ(CountLinesWith(lines, "line 2: the text is not UTF-8"), 1u);
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("Drafts/a.png"));
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("Art/a.psd"));
}

TEST(AssetIgnoreFileReport, ALineWithANulByteIsReportedAsNotUtf8)
{
    std::vector<std::string> lines;
    // UTF-16 text with no byte order mark puts a NUL byte beside each ASCII character.
    constexpr char kText[] = "Drafts/\nA\0r\0t\0/\0\n*.psd\n";
    const AssetIgnoreRules rules =
        LoadWithWarnings("ge_assetignore_nul", std::string(kText, sizeof(kText) - 1), lines);

    EXPECT_EQ(CountLinesWith(lines, "line 2: the text is not UTF-8"), 1u);
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("Drafts/a.png"));
    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("Art/a.psd"));
}

TEST(AssetIgnoreFileReport, AUtf8ByteOrderMarkIsSkipped)
{
    std::vector<std::string> lines;
    const AssetIgnoreRules rules = LoadWithWarnings("ge_assetignore_bom", "\xEF\xBB\xBF" "Drafts/\n", lines);

    EXPECT_TRUE(rules.ShouldIgnoreCanonicalRelativePath("Drafts/a.png"));
    EXPECT_TRUE(lines.empty());
}

TEST(AssetIgnoreFileReport, AUtf16FileIsReportedAndTheBuiltInRulesApply)
{
    std::vector<std::string> lines;
    // "Drafts/\n" as UTF-16 little-endian text with its byte order mark.
    const std::string utf16 = std::string("\xFF\xFE" "D\0r\0a\0f\0t\0s\0/\0\n\0", 18);
    const AssetIgnoreRules rules = LoadWithWarnings("ge_assetignore_utf16", utf16, lines);

    EXPECT_EQ(rules.Signature(), AssetIgnoreRules::CreateDefault().Signature());
    EXPECT_EQ(CountLinesWith(lines, "is UTF-16 text; only the built-in ignore rules apply. Save the file as UTF-8."), 1u);
}

// A reload ends where a reopen ends, for the project root and for a second root with its own file.
TEST_F(AssetIgnoreFileReloadTest, AReloadEndsWhereAReopenEnds)
{
    const fs::path second = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_assetignore_second");
    WriteText(second / "Drafts" / "draft.png", "draft");
    const std::vector<fs::path> files = {m_Root / "Keep" / "kept.png", m_Root / "Drafts" / "draft.png",
                                         second / "Drafts" / "draft.png"};
    AssetSourceDesc secondSource;
    secondSource.Alias = "second";
    secondSource.Root = second;
    secondSource.DerivedIdentity = true;
    secondSource.RequiresScan = true;
    Open();
    ASSERT_TRUE(m_Registry.RegisterSource(secondSource));
    ASSERT_TRUE(m_Registry.IsAssetRegistered(second / "Drafts" / "draft.png"));

    WriteText(m_Root / ".assetignore", "Drafts/\n");
    WriteText(second / ".assetignore", "Drafts/\n");
    m_Registry.ReloadProjectIgnoreRules(IgnoreFileEdit::Written);
    std::vector<bool> afterReload;
    for (const fs::path& file : files)
        afterReload.push_back(m_Registry.IsAssetRegistered(file));
    m_Registry.Shutdown();

    AssetRegistry reopened;
    reopened.SetParserRegistry(&m_Parsers);
    ASSERT_TRUE(reopened.Initialize(m_Root, nullptr));
    reopened.ScanDirectory(m_Root, true);
    ASSERT_TRUE(reopened.RegisterSource(secondSource));
    std::vector<bool> afterReopen;
    for (const fs::path& file : files)
        afterReopen.push_back(reopened.IsAssetRegistered(file));
    reopened.Shutdown();
    std::error_code ec;
    fs::remove_all(second, ec);

    EXPECT_EQ(afterReload, afterReopen);
    EXPECT_EQ(afterReload, (std::vector<bool>{true, false, true}));
}

// A listener hears of the asset that a new rule takes away and of its return when the rule goes,
// as it hears of a watched delete and create.
TEST(AssetIgnoreFileReloadEvents, AListenerHearsOfTheAssetThatLeavesAndComesBack)
{
    const fs::path root = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_assetignore_events");
    const fs::path draft = root / "Drafts" / "draft.png";
    WriteText(root / "Keep" / "kept.png", "kept");
    WriteText(draft, "draft");
    JobSystem::WorkStealingThreadPool pool{2};
    FileSystem::FileReadQueue readQueue{pool};
    auto assets = std::make_unique<AssetManager>();
    ASSERT_TRUE(assets->Initialize(&readQueue));
    assets->SetHotReloadEnabled(true);
    AssetSourceDesc source;
    source.Alias = kAssetSourceAliasProject;
    source.Root = root;
    source.DerivedIdentity = true;
    source.RequiresScan = true;
    ASSERT_TRUE(assets->RegisterSource(source));
    assets->WaitForStartupScan(kAssetSourceAliasProject);
    const GUID draftGuid = assets->GetRegistry().GetAssetGUID(draft);
    ASSERT_FALSE(draftGuid.IsNull());

    std::mutex mutex;
    std::vector<std::pair<AssetEventType, GUID>> events;
    const uint32 handle = assets->GetEventDispatcher().AddCallback(
        [&](const AssetEvent& event)
        {
            std::lock_guard<std::mutex> lock(mutex);
            events.emplace_back(event.EventType, event.AssetGuid);
        });
    std::vector<GUID> changed;
    const EventSubscription filesChanged = assets->FilesChanged.Subscribe(
        [&changed](std::span<const GUID> guids) { changed.insert(changed.end(), guids.begin(), guids.end()); });

    {
        ExpectedAssetWrite write = assets->ExpectWrite(root / ".assetignore");
        WriteText(root / ".assetignore", "Drafts/\n");
        write.Report(root / ".assetignore");
    }
    EXPECT_TRUE(assets->GetRegistry().GetAssetGUID(draft).IsNull());
    assets->Update();
    EXPECT_NE(std::ranges::find(changed, draftGuid), changed.end());

    {
        ExpectedAssetWrite write = assets->ExpectWrite(root / ".assetignore");
        WriteText(root / ".assetignore", "# no rules now\n");
        write.Report(root / ".assetignore");
    }
    const GUID cameGuid = assets->GetRegistry().GetAssetGUID(draft);
    ASSERT_FALSE(cameGuid.IsNull());
    assets->Update();

    assets->GetEventDispatcher().RemoveCallback(handle);
    const auto count = [&events](AssetEventType type, const GUID& guid)
    { return std::ranges::count(events, std::pair<AssetEventType, GUID>{type, guid}); };
    EXPECT_EQ(count(AssetEventType::AssetDestroyed, draftGuid), 1);
    EXPECT_EQ(count(AssetEventType::AssetCreated, cameGuid), 1);
    EXPECT_EQ(count(AssetEventType::AssetLoadFailed, draftGuid), 0);
    assets.reset();
    std::error_code ec;
    fs::remove_all(root, ec);
}

// A rename of .assetignore to another name applies as its removal, and a rename back as its
// return. On Windows the watcher reports each as one rename event; macOS reports a delete and a create.
TEST(AssetIgnoreFileRename, ARenameAwayAndBackRemovesAndRestoresTheRules)
{
    const fs::path root = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_assetignore_rename");
    const fs::path draft = root / "Drafts" / "draft.png";
    WriteText(root / "Keep" / "kept.png", "kept");
    WriteText(draft, "draft");
    WriteText(root / ".assetignore", "Drafts/\n");
    JobSystem::WorkStealingThreadPool pool{2};
    FileSystem::FileReadQueue readQueue{pool};
    auto assets = OpenWatchedProject(root, readQueue);
    ASSERT_TRUE(assets);
    ASSERT_TRUE(assets->GetRegistry().GetAssetGUID(draft).IsNull());
    FileWatchingService::GetInstance().StartWatching();
    const bool armed = ::TestUtils::WaitUntilWatchingIsArmed(root);

    std::error_code ec;
    fs::rename(root / ".assetignore", root / "ignore-rules.txt", ec);
    const bool cameBack = armed && WaitFor([&] { return !assets->GetRegistry().GetAssetGUID(draft).IsNull(); });
    fs::rename(root / "ignore-rules.txt", root / ".assetignore", ec);
    const bool leftAgain = cameBack && WaitFor([&] { return assets->GetRegistry().GetAssetGUID(draft).IsNull(); });

    FileWatchingService::GetInstance().StopWatching();
    assets.reset();
    fs::remove_all(root, ec);
    ASSERT_TRUE(armed) << "the watcher delivered nothing for the folder; the test would measure nothing";
    EXPECT_TRUE(cameBack) << "a rename of .assetignore away did not return the project to the built-in rules";
    EXPECT_TRUE(leftAgain) << "a rename back to .assetignore did not apply its rules";
}

// A volume that ignores case opens ".AssetIgnore" as the project's ignore file, so an edit of it
// applies while the project is open.
TEST(AssetIgnoreFileCase, AFileSpelledInOtherCapitalsAppliesWhileOpen)
{
    const fs::path root = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_assetignore_case");
    const fs::path draft = root / "Drafts" / "draft.png";
    WriteText(root / "Keep" / "kept.png", "kept");
    WriteText(draft, "draft");
    WriteText(root / ".AssetIgnore", "Keep/\n");
    std::error_code ec;
    if (!fs::exists(root / ".assetignore", ec))
    {
        fs::remove_all(root, ec);
        GTEST_SKIP() << "the volume tells names apart by case: only '.assetignore' is the ignore file";
    }
    JobSystem::WorkStealingThreadPool pool{2};
    FileSystem::FileReadQueue readQueue{pool};
    auto assets = OpenWatchedProject(root, readQueue);
    ASSERT_TRUE(assets);
    ASSERT_FALSE(assets->GetRegistry().GetAssetGUID(draft).IsNull());
    FileWatchingService::GetInstance().StartWatching();
    const bool armed = ::TestUtils::WaitUntilWatchingIsArmed(root);

    WriteText(root / ".AssetIgnore", "Drafts/\n");
    const bool left = armed && WaitFor([&] { return assets->GetRegistry().GetAssetGUID(draft).IsNull(); });

    FileWatchingService::GetInstance().StopWatching();
    assets.reset();
    fs::remove_all(root, ec);
    ASSERT_TRUE(armed) << "the watcher delivered nothing for the folder; the test would measure nothing";
    EXPECT_TRUE(left) << "an edit of '.AssetIgnore' did not apply its rules while the project was open";
}

TEST(AssetIgnoreFileCase, AnEditSeenThroughTheRootInOtherCapitalsApplies)
{
    const fs::path root = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_assetignore_rootcase");
    const fs::path draft = root / "Drafts" / "draft.png";
    WriteText(root / "Keep" / "kept.png", "kept");
    WriteText(draft, "draft");
    WriteText(root / ".assetignore", "Keep/\n");
    const fs::path otherRoot = root.parent_path() / ToUpperAscii(PathToUtf8(root.filename()));
    std::error_code ec;
    if (!fs::exists(otherRoot / ".assetignore", ec))
    {
        fs::remove_all(root, ec);
        GTEST_SKIP() << "the volume tells names apart by case: the root in other capitals is another folder";
    }
    // Subscribe first through the other spelling. Where the service shares a watcher by a key without case,
    // the project's events then spell the root in these capitals.
    std::optional<FileWatchSubscription> other;
    other.emplace(FileWatchingService::GetInstance().Subscribe(FilePattern(otherRoot, ".*", {}, true),
                                                               [](const FileChangeEvent&) {}));
    JobSystem::WorkStealingThreadPool pool{2};
    FileSystem::FileReadQueue readQueue{pool};
    auto assets = OpenWatchedProject(root, readQueue);
    ASSERT_TRUE(assets);
    ASSERT_FALSE(assets->GetRegistry().GetAssetGUID(draft).IsNull());
    FileWatchingService::GetInstance().StartWatching();
    // Arm on the spelling the project's events carry: on Windows the project shares the watcher the other spelling
    // opened (the watcher key folds case there), elsewhere the project has a watcher of its own.
#ifdef _WIN32
    const bool armed = ::TestUtils::WaitUntilWatchingIsArmed(otherRoot);
#else
    const bool armed = ::TestUtils::WaitUntilWatchingIsArmed(root);
#endif

    WriteText(root / ".assetignore", "Drafts/\n");
    const bool left = armed && WaitFor([&] { return assets->GetRegistry().GetAssetGUID(draft).IsNull(); });

    FileWatchingService::GetInstance().StopWatching();
    assets.reset();
    other.reset();
    fs::remove_all(root, ec);
    ASSERT_TRUE(armed) << "the watcher delivered nothing for the folder; the test would measure nothing";
    EXPECT_TRUE(left) << "an edit of '.assetignore' seen through the root in other capitals did not apply its rules";
}
