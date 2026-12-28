// Two files of a project can have one key, because the key has no letter case and "ß" is "ss" in it. The asset keeps
// the file that it has. The log names the other one, and nothing removes or replaces either file.

#include "AssetCore/AssetPath.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatchingService.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "WatchedFileEvents.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

void WriteText(const fs::path& file, std::string_view text)
{
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

std::string ReadText(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct TwinNames
{
    const char* Case;
    std::string_view Used;
    std::string_view Unused;
};

constexpr TwinNames kTwins[] = {
    {"LetterCase", "Brick.png", "BRICK.png"},
    {"SharpS", "Strasse.png", "Stra\xC3\x9F" "e.png"},
};

class AssetTwinFiles : public testing::TestWithParam<TwinNames>
{
  protected:
    void SetUp() override
    {
        fs::create_directories(m_Assets);
        WriteText(m_Used, "used");
        WriteText(m_Unused, "unused");
        if (std::distance(fs::directory_iterator(m_Assets), fs::directory_iterator()) != 2)
            GTEST_SKIP() << "This disk has one file for both names.";
        fs::remove(m_Unused);
    }

    void TearDown() override
    {
        if (FileWatchingService::GetInstance().IsWatching())
            FileWatchingService::GetInstance().StopWatching();
        m_Manager.reset();
    }

    // Opens the project as the editor does, with a scan of its files on the job pool.
    void Open()
    {
        m_Manager.reset();
        m_Manager = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Manager->Initialize(m_Assets, &m_ReadQueue, m_Root.Path() / "AssetDatabase.assetdb",
                                          m_Root.Path() / ".Cache" / "AssetDatabase"));
        m_Manager->WaitForStartupScan(kAssetSourceAliasProject);
    }

    // Opens the project with the first file, with a watcher, and then another program writes the second one.
    void OpenThenWriteTheSecond()
    {
        (void)FileWatchingService::GetInstance().StartWatching();
        ASSERT_NO_FATAL_FAILURE(Open());
        m_Manager->SetHotReloadEnabled(true);
        ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(m_Assets));
        WriteText(m_Unused, "unused");
        // The asset of the file that the wait above wrote goes too.
        const std::vector<std::string> used{PathToUtf8(m_Used)};
        RunUntil([&] { return CountWarnings() > 0 && AssetPaths() == used; });
        ASSERT_EQ(CountWarnings(), 1u);
        ASSERT_EQ(AssetPaths(), used);
    }

    static std::vector<std::string> SortedTexts(const std::vector<fs::path>& paths)
    {
        std::vector<std::string> texts;
        for (const fs::path& path : paths)
            texts.push_back(PathToUtf8(path));
        std::ranges::sort(texts);
        return texts;
    }

    std::vector<std::string> AssetPaths() const
    {
        return SortedTexts(m_Manager->GetRegistry().GetRegisteredAssetPaths());
    }

    // The log lines that name the two files.
    std::size_t CountWarnings() const
    {
        Logger::Log::Flush();
        return static_cast<std::size_t>(std::ranges::count_if(
            m_Log, [this](const std::string& line)
            {
                return line.find(PathToUtf8(m_Used)) != std::string::npos &&
                       line.find(PathToUtf8(m_Unused)) != std::string::npos;
            }));
    }

    void RunUntil(const std::function<bool()>& isDone)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!isDone() && std::chrono::steady_clock::now() < end)
        {
            m_Manager->Update();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    const GameEngine::TestUtils::ScopedTempDir m_Root{GameEngine::TestUtils::MakeUniqueTempDirectory("ge_twin_files")};
    const fs::path m_Assets = m_Root.Path() / "Assets";
    const fs::path m_Used = m_Assets / PathFromUtf8(GetParam().Used);
    const fs::path m_Unused = m_Assets / PathFromUtf8(GetParam().Unused);
    std::vector<std::string> m_Log;
    TestLog::ScopedEngineLogCapture m_Capture{&m_Log, Logger::LogLevel::Warning};
    JobSystem::WorkStealingThreadPool m_Pool{2};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    std::unique_ptr<AssetManager> m_Manager;
};

INSTANTIATE_TEST_SUITE_P(Names, AssetTwinFiles, testing::ValuesIn(kTwins),
                         [](const testing::TestParamInfo<TwinNames>& info) { return std::string(info.param.Case); });

TEST_P(AssetTwinFiles, TheAssetKeepsItsFileWhenAStartFindsTheSecond)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    const GUID guid = m_Manager->GetRegistry().GetAssetGUID(m_Used);
    ASSERT_FALSE(guid.IsNull());
    EXPECT_EQ(CountWarnings(), 0u) << "the control: one file is there";
    WriteText(m_Unused, "unused");

    ASSERT_NO_FATAL_FAILURE(Open());
    EXPECT_EQ(AssetPaths(), std::vector<std::string>{PathToUtf8(m_Used)});
    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(m_Used), guid);
    EXPECT_EQ(CountWarnings(), 1u);

    ASSERT_NO_FATAL_FAILURE(Open());
    EXPECT_EQ(AssetPaths(), std::vector<std::string>{PathToUtf8(m_Used)});
    EXPECT_EQ(ReadText(m_Used), "used");
    EXPECT_EQ(ReadText(m_Unused), "unused");
}

// The file gets the name while the project is closed. A row that kept the first name would name no file.
TEST_P(AssetTwinFiles, AStartFollowsTheFileToTheSecondName)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    const GUID guid = m_Manager->GetRegistry().GetAssetGUID(m_Used);
    m_Manager.reset();
    fs::rename(m_Used, m_Unused);

    for (const char* start : {"the first start after it", "the next one"})
    {
        SCOPED_TRACE(start);
        ASSERT_NO_FATAL_FAILURE(Open());
        EXPECT_EQ(AssetPaths(), std::vector<std::string>{PathToUtf8(m_Unused)});
        EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(m_Unused), guid);
    }
    EXPECT_EQ(CountWarnings(), 0u);
}

// The first start of a project that has both files. No row tells which one is used, so the scan chooses.
TEST_P(AssetTwinFiles, OneOfTwoNewFilesIsTheAssetInEachStart)
{
    WriteText(m_Unused, "unused");
    ASSERT_NO_FATAL_FAILURE(Open());
    const std::vector<std::string> first = AssetPaths();
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(CountWarnings(), 1u);

    ASSERT_NO_FATAL_FAILURE(Open());
    EXPECT_EQ(AssetPaths(), first);
}

TEST_P(AssetTwinFiles, ARegistrationOfTheSecondIsRefusedAndTheLogNamesBothOnce)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    WriteText(m_Unused, "unused");
    AssetRegistry& registry = m_Manager->GetRegistry();
    for (int call = 0; call < 3; ++call)
        EXPECT_FALSE(registry.RegisterAsset(m_Unused));
    EXPECT_TRUE(m_Manager->RegisterCreatedFile(m_Unused).IsNull());
    EXPECT_TRUE(registry.RegisterAsset(m_Used)) << "the control";
    EXPECT_EQ(AssetPaths(), std::vector<std::string>{PathToUtf8(m_Used)});
    EXPECT_EQ(CountWarnings(), 1u);
    EXPECT_EQ(PathToUtf8(registry.FindUsedTwin(m_Unused)), PathToUtf8(m_Used));
    EXPECT_TRUE(registry.FindUsedTwin(m_Used).empty());
}

TEST_P(AssetTwinFiles, AChangeOfTheSecondFileIsNoChangeOfTheAsset)
{
    ASSERT_NO_FATAL_FAILURE(OpenThenWriteTheSecond());
    const AssetRegistry& registry = m_Manager->GetRegistry();
    const GUID guid = registry.GetAssetGUID(m_Used);
    std::ptrdiff_t notices = 0;
    const EventSubscription filesChanged = m_Manager->FilesChanged.Subscribe(
        [&](std::span<const GUID> changed) { notices += std::ranges::count(changed, guid); });
    const ::TestUtils::FileEventWitness witness(m_Assets, m_Unused, -1);
    WriteText(m_Unused, "a longer text of the second file");
    RunUntil([&] { return witness.Count() > 0; });
    ASSERT_GT(witness.Count(), 0);
    m_Manager->Update();

    EXPECT_EQ(notices, 0);
    AssetMetadata row;
    ASSERT_TRUE(registry.TryGetAssetMetadata(guid, row));
    EXPECT_EQ(row.FileSize, std::string_view("used").size());
}

TEST_P(AssetTwinFiles, TheSecondBecomesAnAssetWithANewName)
{
    ASSERT_NO_FATAL_FAILURE(OpenThenWriteTheSecond());
    const GUID guid = m_Manager->GetRegistry().GetAssetGUID(m_Used);
    const fs::path renamed = m_Assets / "Other.png";
    fs::rename(m_Unused, renamed);
    RunUntil([&] { return AssetPaths().size() == 2; });
    EXPECT_EQ(AssetPaths(), SortedTexts({renamed, m_Used}));
    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(m_Used), guid);
    EXPECT_NE(m_Manager->GetRegistry().GetAssetGUID(renamed), guid);
}

// The editor renames the file, and tells the asset manager.
TEST_P(AssetTwinFiles, ARenameOfTheSecondThroughTheEditorMakesItAnAsset)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    WriteText(m_Unused, "unused");
    ASSERT_FALSE(m_Manager->GetRegistry().RegisterAsset(m_Unused));
    const fs::path renamed = m_Assets / "Other.png";
    fs::rename(m_Unused, renamed);
    EXPECT_TRUE(m_Manager->RenameAssetPath(m_Unused, renamed));
    EXPECT_EQ(AssetPaths(), SortedTexts({renamed, m_Used}));
}

TEST_P(AssetTwinFiles, ADeleteOfTheSecondLeavesTheAsset)
{
    ASSERT_NO_FATAL_FAILURE(Open());
    WriteText(m_Unused, "unused");
    const GUID guid = m_Manager->GetRegistry().GetAssetGUID(m_Used);
    m_Manager->UnregisterAssetPath(m_Unused); // the editor calls it before the file goes
    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(m_Used), guid);
    fs::remove(m_Unused);
    EXPECT_FALSE(m_Manager->GetRegistry().TryUnregisterAssetByPath(m_Unused));
    EXPECT_EQ(AssetPaths(), std::vector<std::string>{PathToUtf8(m_Used)});

    m_Manager->UnregisterAssetPath(m_Used);
    EXPECT_TRUE(AssetPaths().empty()) << "the control";
}

// Another program gives an asset the name of the second file. That file is no asset, and the first one is not touched.
TEST_P(AssetTwinFiles, ARenameToTheSecondNameLeavesTheFirstAsset)
{
    const fs::path other = m_Assets / "Other.png";
    WriteText(other, "other");
    ASSERT_NO_FATAL_FAILURE(Open());
    const GUID guid = m_Manager->GetRegistry().GetAssetGUID(m_Used);
    const GUID otherGuid = m_Manager->GetRegistry().GetAssetGUID(other);

    fs::rename(other, m_Unused);
    EXPECT_FALSE(m_Manager->RenameAssetPath(other, m_Unused));
    EXPECT_EQ(AssetPaths(), std::vector<std::string>{PathToUtf8(m_Used)});
    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(m_Used), guid);
    EXPECT_EQ(CountWarnings(), 1u);

    fs::rename(m_Unused, other);
    EXPECT_TRUE(m_Manager->RenameAssetPath(m_Unused, other));
    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(other), otherGuid) << "a reference to the asset finds it again";
}

} // namespace
