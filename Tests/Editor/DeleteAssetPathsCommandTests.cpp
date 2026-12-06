// The undoable asset delete on a host where the file watcher also reports the change:
// each asset the delete removes is announced once, and each asset its Undo restores is
// announced once. The files go to the system trash, as an editor delete does.
#include <gtest/gtest.h>

#include "UndoRedo/DeleteAssetPathsCommand.h"
#include "UndoRedo/TagCommands.h"
#include "UndoRedo/UndoRedoService.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BinaryAsset.h"
#include "Assets/FileWatchingService.h"
#include "Core/Engine.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "UI/EditorTags.h"

#include "../Jobs/HeldWorkers.h"
#include "../ScopedCurrentPath.h"
#include "../TestTempDir.h"
#include "../WatchedFileEvents.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;

// Generous against the watcher's own holds (debounce, delete hold), which stretch under load.
constexpr std::chrono::milliseconds kWatcherDeadline{8000};
// Past the watcher's report and the debounce behind it.
constexpr std::chrono::milliseconds kSettle{500};
// A failed removal is made by holding the file open. Only Windows refuses to remove a file that is
// open without delete sharing, as std::ifstream opens it.
constexpr const char* kHeldFileNeedsWindows =
    "holds a file open to make its removal fail; an open file does not stop a removal on this platform";

// Counts the asset events of one type that the pipeline dispatched for each GUID.
class AssetEventLog
{
  public:
    explicit AssetEventLog(AssetManager& assets) : m_Assets(assets)
    {
        m_Handle = m_Assets.GetEventDispatcher().AddCallback(
            [this](const AssetEvent& event)
            {
                std::lock_guard<std::mutex> lock(m_Mutex);
                m_Events.push_back({event.EventType, event.AssetGuid});
            });
    }

    ~AssetEventLog() { m_Assets.GetEventDispatcher().RemoveCallback(m_Handle); }

    AssetEventLog(const AssetEventLog&) = delete;
    AssetEventLog& operator=(const AssetEventLog&) = delete;

    int Count(AssetEventType type, const GUID& guid) const
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        int count = 0;
        for (const Entry& entry : m_Events)
            count += entry.Type == type && entry.Guid == guid ? 1 : 0;
        return count;
    }

  private:
    struct Entry
    {
        AssetEventType Type;
        GUID Guid;
    };

    AssetManager& m_Assets;
    uint32 m_Handle = 0;
    mutable std::mutex m_Mutex;
    std::vector<Entry> m_Events;
};

// A watched source with one asset file and one folder that holds an asset file.
class DeleteAssetPathsCommandTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_delete_asset_paths");
        m_AssetsDir = m_Root / "Assets";
        m_File = m_AssetsDir / "single.bin";
        m_Folder = m_AssetsDir / "Folder";
        m_FolderFile = m_Folder / "inner.bin";
        fs::create_directories(m_Folder);
        std::ofstream(m_File, std::ios::binary) << "single";
        std::ofstream(m_FolderFile, std::ios::binary) << "inner";

        ASSERT_TRUE(m_Assets->Initialize(&m_ReadQueue));
        m_Assets->SetHotReloadEnabled(true);
        AssetSourceDesc source;
        source.Alias = kAssetSourceAliasProject;
        source.Root = m_AssetsDir;
        source.DerivedIdentity = true;
        source.RequiresScan = true;
        source.RegisterFileWatcher = true;
        // A store, as the Editor's project has, so that asset tags can be written. Outside the watched folder.
        source.AuthoritativeDbFile = m_Root / "AssetDatabase.assetdb";
        source.CacheRoot = m_Root / ".Cache" / "AssetDatabase";
        ASSERT_TRUE(m_Assets->RegisterSource(source));
        m_Assets->WaitForStartupScan(kAssetSourceAliasProject);
        FileWatchingService::GetInstance().StartWatching();
        ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(m_AssetsDir)) << "the watcher never came up";

        m_FileGuid = m_Assets->GetRegistry().GetAssetGUID(m_File);
        m_FolderFileGuid = m_Assets->GetRegistry().GetAssetGUID(m_FolderFile);
        ASSERT_FALSE(m_FileGuid.IsNull());
        ASSERT_FALSE(m_FolderFileGuid.IsNull());
    }

    void TearDown() override
    {
        // First, while the folder still exists: the engine leaves it before it is removed. SetWorkspaceRoot takes no
        // empty path, so a process that had no root keeps this one.
        if (m_MovedWorkspaceRoot && !m_PreviousWorkspaceRoot.empty())
            EngineCore::GetInstance().SetWorkspaceRoot(m_PreviousWorkspaceRoot);
        FileWatchingService::GetInstance().StopWatching();
        m_Assets.reset();
        std::error_code ec;
        fs::remove_all(m_Root, ec);
    }

    // Opens the fixture's folder as the engine's project; TearDown puts the earlier root back.
    void OpenAsProject()
    {
        fs::create_directories(m_Root / ".Editor");
        std::ofstream(m_Root / ".Editor" / "ProjectSettings.json", std::ios::binary) << "{}";
        m_PreviousWorkspaceRoot = EngineCore::GetInstance().GetWorkspaceRoot();
        m_MovedWorkspaceRoot = true;
        EngineCore::GetInstance().SetWorkspaceRoot(m_Root);
    }

    std::unique_ptr<Editor::DeleteAssetPathsCommand> MakeCommand(std::vector<fs::path> paths)
    {
        return std::make_unique<Editor::DeleteAssetPathsCommand>(std::move(paths), m_Assets.get(), m_Root / "Staging",
                                                                 std::function<void()>{});
    }

    // Makes the file's asset resident, as an open scene holds it.
    SharedPtr<Asset> LoadFile()
    {
        AssetMetadata metadata;
        if (!m_Assets->GetRegistry().TryGetAssetMetadata(m_FileGuid, metadata))
            return nullptr;
        auto asset = std::make_shared<BinaryAsset>(metadata.Guid, metadata.Path, metadata.Type);
        if (!asset->Load())
            return nullptr;
        m_Assets->RegisterLoadedAsset(m_FileGuid, asset);
        return asset;
    }

    JobSystem::WorkStealingThreadPool m_Pool{2};
    FileSystem::FileReadQueue m_ReadQueue{m_Pool};
    std::unique_ptr<AssetManager> m_Assets = std::make_unique<AssetManager>();
    fs::path m_Root;
    fs::path m_AssetsDir;
    fs::path m_File;
    fs::path m_Folder;
    fs::path m_FolderFile;
    GUID m_FileGuid;
    GUID m_FolderFileGuid;
    fs::path m_PreviousWorkspaceRoot;
    bool m_MovedWorkspaceRoot = false;
};
} // namespace

// The command announces the removal itself, and the watcher's report of the same
// removal announces nothing more. A resident asset is not reloaded from a file that is gone.
TEST_F(DeleteAssetPathsCommandTest, DeleteAnnouncesEachRemovedAssetOnce)
{
    const SharedPtr<Asset> resident = LoadFile();
    ASSERT_NE(resident, nullptr);
    AssetEventLog events(*m_Assets);
    std::vector<GUID> changed;
    const EventSubscription filesChanged = m_Assets->FilesChanged.Subscribe(
        [&changed](std::span<const GUID> guids) { changed.insert(changed.end(), guids.begin(), guids.end()); });
    ::TestUtils::FileEventWitness fileReport(m_AssetsDir, m_File);
    ::TestUtils::FileEventWitness folderReport(m_AssetsDir, m_Folder);

    auto command = MakeCommand({m_File, m_Folder});
    command->Do();
    ASSERT_FALSE(fs::exists(m_File));
    ASSERT_FALSE(fs::exists(m_Folder));
    ASSERT_TRUE(GameEngine::Tests::WaitUntil([&fileReport, &folderReport]
                                             { return fileReport.Count() > 0 && folderReport.Count() > 0; },
                                             kWatcherDeadline))
        << "the watcher never reported the removal, so this run cannot show that its report adds nothing";
    std::this_thread::sleep_for(kSettle);
    m_Assets->Update();

    EXPECT_EQ(events.Count(AssetEventType::AssetDestroyed, m_FileGuid), 1);
    EXPECT_EQ(events.Count(AssetEventType::AssetDestroyed, m_FolderFileGuid), 1);
    EXPECT_TRUE(m_Assets->GetRegistry().GetAssetGUID(m_File).IsNull());
    ASSERT_NE(std::ranges::find(changed, m_FileGuid), changed.end())
        << "the reload pass never took the removal, so this run cannot show that it reloads nothing";
    EXPECT_EQ(events.Count(AssetEventType::AssetLoadFailed, m_FileGuid), 0);
}

// A removal that fails (another program holds the file open) leaves the asset registered.
TEST_F(DeleteAssetPathsCommandTest, AFailedDeleteLeavesTheAssetRegistered)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    AssetEventLog events(*m_Assets);
    auto command = MakeCommand({m_File});
    {
        // Opened without delete sharing, so neither the trash nor the removal can take it.
        std::ifstream held(m_File, std::ios::binary);
        ASSERT_TRUE(held.is_open());
        command->Do();
    }

    ASSERT_TRUE(fs::exists(m_File));
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_File), m_FileGuid);
    EXPECT_EQ(events.Count(AssetEventType::AssetCreated, m_FileGuid), 1);
#endif
}

// Undo puts the files back and announces each restored asset once, the folder's file
// included, whether the watcher reports the restored folder or each file under it.
TEST_F(DeleteAssetPathsCommandTest, UndoAnnouncesEachRestoredAssetOnce)
{
    auto command = MakeCommand({m_File, m_Folder});
    {
        // The removal's report comes first, so it cannot land after the restore.
        ::TestUtils::FileEventWitness fileRemoved(m_AssetsDir, m_File);
        ::TestUtils::FileEventWitness folderRemoved(m_AssetsDir, m_Folder);
        command->Do();
        ASSERT_TRUE(GameEngine::Tests::WaitUntil([&fileRemoved, &folderRemoved]
                                                 { return fileRemoved.Count() > 0 && folderRemoved.Count() > 0; },
                                                 kWatcherDeadline));
        std::this_thread::sleep_for(kSettle);
    }

    AssetEventLog events(*m_Assets);
    ::TestUtils::FileEventWitness fileReport(m_AssetsDir, m_File);
    ::TestUtils::FileEventWitness folderReport(m_AssetsDir, m_Folder);
    command->Undo();
    ASSERT_TRUE(fs::exists(m_File));
    ASSERT_TRUE(fs::exists(m_FolderFile));
    ASSERT_TRUE(GameEngine::Tests::WaitUntil([&fileReport, &folderReport]
                                             { return fileReport.Count() > 0 && folderReport.Count() > 0; },
                                             kWatcherDeadline))
        << "the watcher never reported the restore, so this run cannot show that its report adds nothing";
    std::this_thread::sleep_for(kSettle);

    EXPECT_EQ(events.Count(AssetEventType::AssetCreated, m_FileGuid), 1);
    EXPECT_EQ(events.Count(AssetEventType::AssetCreated, m_FolderFileGuid), 1);
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_FolderFile), m_FolderFileGuid);
}

// An Undo whose staging cannot be cleared has still put the file back, announces it, and does not
// send the user to the system trash for it.
TEST_F(DeleteAssetPathsCommandTest, AnUndoThatCannotClearItsStagingAnnouncesTheRestoredFile)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    auto command = MakeCommand({m_File});
    {
        ::TestUtils::FileEventWitness fileRemoved(m_AssetsDir, m_File);
        command->Do();
        ASSERT_TRUE(GameEngine::Tests::WaitUntil([&fileRemoved] { return fileRemoved.Count() > 0; }, kWatcherDeadline));
        std::this_thread::sleep_for(kSettle);
    }

    // Held without delete sharing: the move back becomes a copy, and the staged file stays.
    std::ifstream held(m_Root / "Staging" / "0_single.bin", std::ios::binary);
    ASSERT_TRUE(held.is_open());
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        command->Undo();
        Logger::Log::Flush();
    }

    ASSERT_TRUE(fs::exists(m_File));
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_File), m_FileGuid);
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "failed to clear staging"), 1u)
        << "the capture saw no warning, so it cannot show that no error was logged";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "recover it from the OS trash"), 0u);
#endif
}

// A relative path names a place in the project, whatever the working directory is.
TEST_F(DeleteAssetPathsCommandTest, ARelativePathIsReadAgainstTheProjectRoot)
{
    AssetEventLog events(*m_Assets);
    const GameEngine::TestUtils::ScopedCurrentPath elsewhere(m_Root);
    ASSERT_TRUE(elsewhere.IsActive());

    m_Assets->UnregisterAssetPath(fs::path("Folder"));

    EXPECT_TRUE(m_Assets->GetRegistry().GetAssetGUID(m_FolderFile).IsNull());
    EXPECT_EQ(events.Count(AssetEventType::AssetDestroyed, m_FolderFileGuid), 1);
}

// A tag removal on this watched source, recorded as the Settings page records it (Apply, then CommitAlreadyApplied)
// and as the history runs a command (Execute): each is one undo step, and one Undo tags every asset again.
TEST_F(DeleteAssetPathsCommandTest, ATagRemovalIsOneStepAndItsUndoTagsEveryAssetAgain)
{
    OpenAsProject();
    const fs::path third = m_AssetsDir / "third.bin";
    std::ofstream(third, std::ios::binary) << "third";
    const std::vector<fs::path> tagged{m_File, m_FolderFile, third};
    AssetRegistry& registry = m_Assets->GetRegistry();
    const EditorTagDefinition removed = EditorTags::GetDefaults()[0];
    const auto tagsOf = [&registry](const fs::path& path)
    {
        std::string value;
        registry.TryGetMetaValue(path, "tags", value);
        return value;
    };
    const auto pathsWithTag = [&](const std::string& name)
    {
        std::vector<fs::path> out;
        std::ranges::copy_if(tagged, std::back_inserter(out), [&](const fs::path& path) { return tagsOf(path) == name; });
        return out;
    };
    const auto stripTag = [&](const std::string& name)
    {
        for (const fs::path& path : pathsWithTag(name))
            registry.SetMetaValue(path, "tags", "");
    };
    const auto restoreTag = [&registry](const std::string& name, const std::vector<fs::path>& paths)
    {
        for (const fs::path& path : paths)
            registry.SetMetaValue(path, "tags", name);
    };

    for (const bool recordedAfterApply : {true, false})
    {
        SCOPED_TRACE(recordedAfterApply ? "Apply, then CommitAlreadyApplied" : "Execute");
        ASSERT_TRUE(EditorTags::Save(EditorTags::GetDefaults()));
        for (const fs::path& path : tagged)
        {
            ASSERT_TRUE(registry.SetMetaValue(path, "tags", removed.Name)) << path;
            ASSERT_EQ(tagsOf(path), removed.Name) << path;
        }
        Editor::UndoRedoService history;
        auto command = std::make_unique<Editor::RemoveTagCommand>(removed, 0, nullptr, stripTag, pathsWithTag, restoreTag);
        if (recordedAfterApply)
        {
            ASSERT_TRUE(command->Apply());
            history.CommitAlreadyApplied(std::move(command));
        }
        else
        {
            history.Execute(std::move(command));
        }
        for (const fs::path& path : tagged)
            ASSERT_EQ(tagsOf(path), "") << path;
        ASSERT_EQ(history.GetUndoCount(), 1u);

        history.Undo();
        for (const fs::path& path : tagged)
            EXPECT_EQ(tagsOf(path), removed.Name) << path;
        EXPECT_EQ(history.GetUndoCount(), 0u);
    }
}
