// The undoable asset delete on a host where the file watcher also reports the change:
// each asset the delete removes is announced once, and each asset its Undo restores is
// announced once. A delete or an undo that the system refuses loses no file. The files go to the trash of
// TrashStub.cpp.
#include <gtest/gtest.h>

#include "NetworkPathOf.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedNewFilesDenied.h"

#include "Assets/AssetCreation.h"
#include "UndoRedo/CreateAssetFileCommand.h"
#include "UndoRedo/DeleteAssetPathsCommand.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/TagCommands.h"
#include "UndoRedo/UndoRedoService.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BinaryAsset.h"
#include "Assets/FileWatchingService.h"
#include "Core/Engine.h"
#include "EngineLogCapture.h"
#include "SceneViewNoticeRecorder.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "UI/EditorTags.h"

#include "../ActDuringCopy.h"
#include "../Jobs/HeldWorkers.h"
#include "../EarlierProjectSession.h"
#include "../ScopedCurrentPath.h"
#include "../ScopedDeepTempDir.h"
#include "../ScopedFileSizeLimit.h"
#include "../TestLinks.h"
#include "../TestTempDir.h"
#include "../WatchedFileEvents.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <share.h>

// <windows.h> would make the engine's GUID ambiguous.
extern "C" __declspec(dllimport) struct HINSTANCE__* __stdcall LoadLibraryW(const wchar_t* path);
extern "C" __declspec(dllimport) int __stdcall FreeLibrary(struct HINSTANCE__* library);
#endif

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

constexpr const char* kNetworkNeedsShare =
    "the user cannot open the drive of the temp folder as a share of this computer";

std::string ReadBytes(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

#if defined(_WIN32)
void CloseNotInTrashNotice()
{
    if (const std::function<void()> close = Editor::TestStubs::StandingNotInTrashNotice().Second.OnInvoke)
        close();
}

// A file that another program holds, with the share mode `share` of <share.h>.
class HeldFile
{
  public:
    HeldFile(const fs::path& path, int share)
        : m_File(_wfsopen(FileSystem::ExtendedLengthPath(path).c_str(), L"rb", share))
    {
    }
    ~HeldFile() { Release(); }
    HeldFile(const HeldFile&) = delete;
    HeldFile& operator=(const HeldFile&) = delete;

    bool IsHeld() const { return m_File != nullptr; }
    void Release()
    {
        if (m_File)
            std::fclose(std::exchange(m_File, nullptr));
    }

  private:
    std::FILE* m_File;
};
#endif

// True for a path of any length.
bool IsThere(const fs::path& path)
{
    return fs::exists(FileSystem::ExtendedLengthPath(path));
}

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

std::string ContentOf(const Asset& asset)
{
    const auto& binary = dynamic_cast<const BinaryAsset&>(asset);
    return std::string(reinterpret_cast<const char*>(binary.GetData()), static_cast<size_t>(binary.GetDataSize()));
}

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
        GameEngine::TestUtils::LeaveDatabaseOfEarlierSession(source.AuthoritativeDbFile);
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
                                                                 std::function<void(Editor::ReplayResult)>{});
    }

    // Runs a delete of m_Folder. `afterCopy` runs when the copy for the undo is whole and no trash has the folder yet.
    // Nobody can take the folder away meanwhile.
    void DoWithAFolderThatStays(Editor::DeleteAssetPathsCommand& command, const std::function<void()>& afterCopy)
    {
        const auto handle = m_Assets->GetEventDispatcher().AddCallback(
            [this, &afterCopy](const AssetEvent& event)
            {
                if (event.EventType == AssetEventType::AssetDestroyed && event.AssetGuid == m_FolderFileGuid)
                    afterCopy();
            });
        {
#ifdef _WIN32
            const HeldFile held(m_FolderFile, _SH_DENYWR);
            ASSERT_TRUE(held.IsHeld());
#else
            const ScopedNewFilesDenied denied(m_AssetsDir); // nothing leaves it either
            ASSERT_TRUE(denied.IsDenied());
#endif
            command.Do();
        }
        m_Assets->GetEventDispatcher().RemoveCallback(handle);
    }

    // As a drag in the Assets panel does. Without the announcement, the watcher can apply the rename first, and then
    // RenameAssetPath finds no asset at the old path.
    void MoveFile(const fs::path& from, const fs::path& to)
    {
        ExpectedAssetWrite write = m_Assets->ExpectWritesUnder(to);
        fs::rename(from, to);
        ASSERT_TRUE(m_Assets->RenameAssetPath(from, to));
        write.Report(to);
    }

    // Another program's new file, which the watcher reports.
    void PutAnotherFileAt(const fs::path& path)
    {
        std::ofstream(path, std::ios::binary) << "another";
        ASSERT_TRUE(m_Assets->GetRegistry().RegisterAsset(path));
    }

    // Files around the folder's file in each order of a walk, and an empty folder. All have the bytes "beside".
    void FillFolder()
    {
        fs::create_directories(m_Folder / "nothing");
        for (const fs::path& file : BesideInner())
            std::ofstream(file, std::ios::binary) << "beside";
    }

    std::vector<fs::path> BesideInner() const { return {m_Folder / "a_first.bin", m_Folder / "z_last.bin"}; }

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

// A removal that fails (another program holds the file open) leaves the asset registered. The file is no folder, so
// nothing walks its copy.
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
        std::vector<std::string> lines;
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        command->Do();
        Logger::Log::Flush();
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "was not deleted"), 1u);
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "walking"), 0u);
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
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "cannot put"), 0u);
#endif
}

// A file is at the place of the folder, so the undo cannot put the folder's file back. It takes the other file away
// again, says so, and the step stays for the next undo.
TEST_F(DeleteAssetPathsCommandTest, AnUndoThatCannotPutAFileBackBringsNoneBackAndKeepsItsStep)
{
    Editor::UndoRedoService history;
    history.Execute(MakeCommand({m_FolderFile, m_File}));
    ASSERT_FALSE(fs::exists(m_File));
    ASSERT_FALSE(fs::exists(m_FolderFile));
    fs::remove_all(m_Folder);
    std::ofstream(m_Folder, std::ios::binary) << "in the way";
    ASSERT_TRUE(fs::is_regular_file(m_Folder));
    Editor::TestStubs::LastSceneViewNotice().clear();

    history.Undo();
    EXPECT_FALSE(fs::exists(m_File));
    EXPECT_TRUE(m_Assets->GetRegistry().GetAssetGUID(m_File).IsNull());
    EXPECT_EQ(history.GetUndoCount(), 1u);
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("\"inner.bin\""), std::string::npos) << notice;

    ASSERT_TRUE(fs::remove(m_Folder));
    history.Undo();
    EXPECT_EQ(ReadBytes(m_File), "single");
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_FolderFile), m_FolderFileGuid);
    EXPECT_EQ(history.GetUndoCount(), 0u);
}

// Another program makes a file at the second path while the undo brings the first one back. The undo does not write
// over that file, takes the first one away again, and says what is in the way.
TEST_F(DeleteAssetPathsCommandTest, AnUndoKeepsAFileThatAnotherProgramMakesWhileItRuns)
{
    auto command = MakeCommand({m_FolderFile, m_File});
    command->Do();
    const uint32 handle = m_Assets->GetEventDispatcher().AddCallback(
        [this](const AssetEvent& event)
        {
            if (event.EventType == AssetEventType::AssetCreated && event.AssetGuid == m_FileGuid)
                std::ofstream(m_FolderFile, std::ios::binary) << "another";
        });
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Refused);
    m_Assets->GetEventDispatcher().RemoveCallback(handle);
    EXPECT_EQ(ReadBytes(m_FolderFile), "another");
    EXPECT_FALSE(fs::exists(m_File));
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("\"inner.bin\" back, because something else is at its path"), std::string::npos) << notice;

    ASSERT_TRUE(fs::remove(m_FolderFile));
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    EXPECT_EQ(ReadBytes(m_File), "single");
}

// A program opens a file as soon as the undo brings it back, so the undo cannot take it away again when the next path
// fails. The file stays, the Log says so, and staging has the whole copy.
TEST_F(DeleteAssetPathsCommandTest, ARestoredFileThatCannotBeTakenAwayAgainIsNamedInTheLog)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    auto command = MakeCommand({m_FolderFile, m_File});
    command->Do();
    fs::remove_all(m_Folder);
    std::ofstream(m_Folder, std::ios::binary) << "in the way";
    std::ifstream loader;
    const uint32 handle = m_Assets->GetEventDispatcher().AddCallback(
        [this, &loader](const AssetEvent& event)
        {
            if (event.EventType == AssetEventType::AssetCreated && event.AssetGuid == m_FileGuid)
                loader.open(m_File, std::ios::binary);
        });

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Refused);
        Logger::Log::Flush();
    }
    m_Assets->GetEventDispatcher().RemoveCallback(handle);
    ASSERT_TRUE(loader.is_open()) << "nothing held the file, so this run shows nothing";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "could not be deleted again"), 1u);
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_File), m_FileGuid);
    command.reset();
    EXPECT_EQ(ReadBytes(m_Root / "Staging" / "1_single.bin"), "single");
#endif
}

// The step after the delete made a file with the name of a deleted one. A jump that the delete refuses redoes that
// step, and the deleted file is not under it.
TEST_F(DeleteAssetPathsCommandTest, ARefusedJumpRedoesALaterFileAndLosesNoDeletedOne)
{
    Editor::UndoRedoService history;
    history.Execute(MakeCommand({m_FolderFile, m_File}));
    std::ofstream(m_File, std::ios::binary) << "later";
    history.CommitAlreadyApplied(std::make_unique<Editor::CreateAssetFileCommand>("Create", m_File, m_Assets.get()));
    std::ofstream(m_FolderFile, std::ios::binary) << "imported";

    EXPECT_FALSE(history.Checkout(history.GetRootNodeId()));
    EXPECT_EQ(ReadBytes(m_File), "later");
    EXPECT_EQ(ReadBytes(m_FolderFile), "imported");

    ASSERT_TRUE(fs::remove(m_FolderFile));
    history.Undo();
    history.Undo();
    EXPECT_EQ(ReadBytes(m_File), "single");
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
}

// Play Mode's Apply runs a delete that ran already. The second run keeps the copy, also when a new file has the name.
TEST_F(DeleteAssetPathsCommandTest, ADeleteThatRunsAgainKeepsItsCopyAndANewFileAtThePath)
{
    auto command = MakeCommand({m_File});
    command->Do();
    ASSERT_FALSE(fs::exists(m_File));
    command->Do();
    std::ofstream(m_File, std::ios::binary) << "new";
    command->Do();
    EXPECT_EQ(ReadBytes(m_File), "new");

    ASSERT_TRUE(fs::remove(m_File));
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_File), "single");
}

// A new file at the path stays. The deleted one stays in staging, also after the step left the history, and the Log
// names it.
TEST_F(DeleteAssetPathsCommandTest, AnUndoKeepsANewFileAtThePathAndTheCopyOfTheDeletedOne)
{
    auto command = MakeCommand({m_File});
    command->Do();
    ASSERT_FALSE(fs::exists(m_File));
    std::ofstream(m_File, std::ios::binary) << "new";
    const fs::path staged = m_Root / "Staging" / "0_single.bin";
    Editor::TestStubs::LastSceneViewNotice().clear();

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Refused);
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, PathToNativeUtf8(staged)), 1u);
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("something else is at its path"), std::string::npos) << notice;
    command.reset();
    EXPECT_EQ(ReadBytes(m_File), "new");
    EXPECT_EQ(ReadBytes(staged), "single");
}

// A drive that is away hides the copy, so the step does not hold up the undos before it. The copy stays for a redo and
// an undo when the drive is back, and also when the step leaves the history.
TEST_F(DeleteAssetPathsCommandTest, AnUndoThatDoesNotFindItsCopyLetsTheHistoryGoOnAndKeepsTheCopy)
{
    const fs::path staging = m_Root / "Staging";
    const fs::path away = m_Root / "Away";
    for (const bool comesBackInTheHistory : {true, false})
    {
        SCOPED_TRACE(comesBackInTheHistory);
        auto history = std::make_unique<Editor::UndoRedoService>();
        history->Execute(MakeCommand({m_File}));
        ASSERT_FALSE(fs::exists(m_File));
        fs::rename(staging, away);
        history->Undo();
        EXPECT_FALSE(fs::exists(m_File));
        EXPECT_EQ(history->GetUndoCount(), 0u);
        fs::rename(away, staging);

        if (comesBackInTheHistory)
        {
            history->Redo();
            history->Undo();
            EXPECT_EQ(ReadBytes(m_File), "single");
        }
        else
        {
            history.reset();
            EXPECT_EQ(ReadBytes(staging / "0_single.bin"), "single");
        }
    }
}

// Another program holds one file of the staged folder, so the copy back stops in the middle. No part of the folder
// stays at the path, and the next undo brings all of it.
TEST_F(DeleteAssetPathsCommandTest, AnUndoThatStopsInTheMiddleOfAFolderLeavesNoPartOfIt)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    FillFolder();
    auto command = MakeCommand({m_Folder});
    command->Do();
    ASSERT_FALSE(fs::exists(m_Folder));
    HeldFile held(m_Root / "Staging" / "0_Folder" / "inner.bin", _SH_DENYRW);
    ASSERT_TRUE(held.IsHeld());
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Refused);
    held.Release();
    EXPECT_FALSE(fs::exists(m_Folder));

    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    for (const fs::path& file : BesideInner())
        EXPECT_EQ(ReadBytes(file), "beside") << file;
#endif
}

// The undo could not clear its staging, because another program holds a staged file. A redo then copies the folder as
// it is now, without the file that the user removed after the undo.
TEST_F(DeleteAssetPathsCommandTest, ARedoAfterAnUndoThatLeftItsCopyStagesTheFolderAsItIsNow)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    FillFolder();
    auto command = MakeCommand({m_Folder});
    command->Do();
    const fs::path removed = BesideInner().back();
    const fs::path stagedRemoved = m_Root / "Staging" / "0_Folder" / removed.filename();
    {
        const HeldFile held(stagedRemoved, _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    }
    ASSERT_TRUE(fs::exists(stagedRemoved)) << "the undo cleared its copy, so this run shows nothing";
    ASSERT_TRUE(fs::remove(removed));

    command->Redo();
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    EXPECT_FALSE(fs::exists(removed));
#endif
}

// Another program holds a file of the folder, so the Recycle Bin does not take the folder. Nothing deletes the other
// files then: they are the same ones as before, with their times, and no copy stays.
TEST_F(DeleteAssetPathsCommandTest, AFolderThatTheTrashDoesNotTakeStaysAsItIs)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    FillFolder();
    std::vector<fs::file_time_type> times;
    for (const fs::path& file : BesideInner())
        times.push_back(fs::last_write_time(file));
    auto command = MakeCommand({m_Folder});
    {
        const HeldFile held(m_FolderFile, _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        command->Do();
    }
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "\"Folder\" was not deleted, because the Recycle Bin did not take it. Make sure that no other program has "
              "a file in it open and that you can write to its folder, then delete it again.");
    for (std::size_t index = 0; index < times.size(); ++index)
        EXPECT_EQ(fs::last_write_time(BesideInner()[index]), times[index]) << BesideInner()[index];
    EXPECT_FALSE(fs::exists(m_Root / "Staging" / "0_Folder"));
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_FolderFile), m_FolderFileGuid);
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::PassedOver);
#endif
}

// The trash says that the folder stays, and a file of it is gone, as after a trash that deletes a folder file by file.
// The file goes here after its copy is made. It comes back, and only then the copy goes.
TEST_F(DeleteAssetPathsCommandTest, AFileThatIsGoneFromAFolderThatTheTrashDoesNotTakeComesBack)
{
    FillFolder();
    const fs::path gone = BesideInner().front();
    bool wasDeleted = false;
    auto command = MakeCommand({m_Folder});
    ASSERT_NO_FATAL_FAILURE(DoWithAFolderThatStays(*command, [&]
                                                   { wasDeleted = fs::remove(gone); }));
    ASSERT_TRUE(wasDeleted) << "the folder missed no file, so this run shows nothing";
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("did not take it"), std::string::npos) << notice;
    EXPECT_TRUE(notice.starts_with("\"Folder\" was not deleted, because ")) << notice;
    EXPECT_EQ(ReadBytes(gone), "beside");
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    EXPECT_FALSE(fs::exists(m_Root / "Staging" / "0_Folder"));
}

// The disk is full when the file comes back. No cut file stays at its path, because the undo that the notice asks for
// would take it for the whole one and remove the copy.
TEST_F(DeleteAssetPathsCommandTest, AFileThatAFullDiskDoesNotTakeBackComesWholeWithTheUndo)
{
#ifdef _WIN32
    GTEST_SKIP() << "a limit for the size of a file needs Linux or macOS";
#else
    FillFolder();
    const fs::path gone = BesideInner().front();
    std::optional<GameEngine::TestUtils::ScopedFileSizeLimit> twoBytesFit;
    auto command = MakeCommand({m_Folder});
    ASSERT_NO_FATAL_FAILURE(DoWithAFolderThatStays(*command,
                                                   [&]
                                                   {
                                                       if (fs::remove(gone))
                                                           twoBytesFit.emplace(2);
                                                   }));
    ASSERT_TRUE(twoBytesFit) << "the folder missed no file, so this run shows nothing";
    twoBytesFit.reset();
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("did not take it"), std::string::npos) << notice;
    EXPECT_NE(notice.find("some of its files could not be put back"), std::string::npos) << notice;
    EXPECT_FALSE(fs::exists(gone)) << ReadBytes(gone);

    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(gone), "beside");
#endif
}

// There is no Recycle Bin on a network drive, and another program holds a file in a folder below the deleted one, so
// the removal stops in the middle. The other files come back beside the held one, which takes no write, and no copy
// stays. The notice names the held file.
TEST_F(DeleteAssetPathsCommandTest, AFailedDeleteOfAFolderLosesNoFile)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    const fs::path onNetwork = EditorTesting::NetworkPathOf(m_Folder);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    FillFolder();
    const fs::path below = m_Folder / "m_below";
    fs::create_directories(below);
    for (const char* name : {"a_first.bin", "held.bin", "z_last.bin"})
        std::ofstream(below / name, std::ios::binary) << "below";
    auto command = MakeCommand({onNetwork});
    {
        const HeldFile held(below / "held.bin", _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        command->Do();
    }
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("\"Folder\" was not deleted, because the system does not delete "
                                   "\"m_below/held.bin\" in it ("))
        << notice;
    EXPECT_TRUE(notice.ends_with("then delete it again.")) << notice;
    EXPECT_FALSE(fs::exists(m_Root / "Staging" / "0_Folder"));
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    for (const fs::path& file : BesideInner())
        EXPECT_EQ(ReadBytes(file), "beside") << file;
    for (const char* name : {"a_first.bin", "held.bin", "z_last.bin"})
        EXPECT_EQ(ReadBytes(below / name), "below") << name;
    EXPECT_TRUE(fs::is_directory(m_Folder / "nothing"));
#endif
}

// Another program holds the file at the redo of its delete, so nothing is deleted: the step stays undone, and the
// notice says what to do. The next redo deletes the file.
TEST_F(DeleteAssetPathsCommandTest, ARedoOfADeleteThatDeletesNothingIsRefused)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    auto command = MakeCommand({m_File});
    command->Do();
    ASSERT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    {
        const HeldFile held(m_File, _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Refused);
    }
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("\"single.bin\" was not deleted"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    EXPECT_EQ(ReadBytes(m_File), "single");
    EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Written);
    EXPECT_FALSE(fs::exists(m_File));
#endif
}

// Another program holds one of two files at the redo of their delete. The other one is deleted, so the redo is done,
// and the notice does not send the user to a second one.
TEST_F(DeleteAssetPathsCommandTest, ARedoThatDeletesOnlySomePathsSaysToDeleteTheOthersAgain)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    auto command = MakeCommand({m_File, m_FolderFile});
    command->Do();
    ASSERT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    {
        const HeldFile held(m_File, _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Written);
    }
    EXPECT_FALSE(fs::exists(m_FolderFile));
    EXPECT_EQ(ReadBytes(m_File), "single");
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("\"single.bin\" was not deleted")) << notice;
    EXPECT_TRUE(notice.ends_with("then delete it again.")) << notice;
#endif
}

// Another program lets no one read the file and the folder's file, so no copy can be made for the undo: both paths
// stay, and one notice speaks for both.
TEST_F(DeleteAssetPathsCommandTest, ADeleteThatCannotMakeItsCopiesSaysSo)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    auto command = MakeCommand({m_File, m_Folder});
    {
        const HeldFile held(m_File, _SH_DENYRW);
        const HeldFile heldInFolder(m_FolderFile, _SH_DENYRW);
        ASSERT_TRUE(held.IsHeld() && heldInFolder.IsHeld());
        command->Do();
    }
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("\"single.bin\" was not deleted, because its copy for the undo could not be made ("))
        << notice;
    EXPECT_TRUE(notice.ends_with("The Log names both paths that were not deleted.")) << notice;
    EXPECT_EQ(ReadBytes(m_File), "single");
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
#endif
}

// A file has the place of the folder for the copies, so none can be made, as on a full disk. The user can delete the
// paths without them, and the step has nothing to bring back then. The undo of the create of the file keeps another file
// that has its path now, and one that had it since.
TEST_F(DeleteAssetPathsCommandTest, ADeleteWithoutItsCopiesAsksToDeleteWithoutUndo)
{
    Editor::CreateAssetFileCommand create("Create Asset", m_File, m_Assets.get());
    std::ofstream(m_Root / "Staging", std::ios::binary) << "in the way";
    auto command = MakeCommand({m_File, m_Folder});
    command->Do();
    ASSERT_EQ(ReadBytes(m_File), "single");
    ASSERT_EQ(ReadBytes(m_FolderFile), "inner");

    const Editor::TestStubs::RecordedNoticeAction offer = Editor::TestStubs::LastSceneViewNoticeAction();
    ASSERT_TRUE(offer.OnInvoke) << Editor::TestStubs::LastSceneViewNotice();
    EXPECT_EQ(offer.Label, "Delete Without Undo");
    offer.OnInvoke();
    EXPECT_FALSE(fs::exists(m_File));
    EXPECT_FALSE(fs::exists(m_Folder));
    AssetMetadata metadata;
    EXPECT_FALSE(m_Assets->GetRegistry().TryGetAssetMetadata(m_FileGuid, metadata));
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::PassedOver);

    const fs::path other = m_AssetsDir / "other.bin";
    ASSERT_NO_FATAL_FAILURE(PutAnotherFileAt(m_File));
    {
        const Editor::HistoryReplayScope agreed({.TakesEachChange = true});
        EXPECT_EQ(create.TryUndo(), Editor::ReplayResult::PassedOver);
    }
    EXPECT_EQ(create.GetSkipReason(),
              "in single.bin: the file of this step was deleted, and another file has its name now");
    EXPECT_EQ(ReadBytes(m_File), "another");
    ASSERT_NO_FATAL_FAILURE(MoveFile(m_File, other));
    EXPECT_EQ(create.TryUndo(), Editor::ReplayResult::PassedOver);
    EXPECT_EQ(create.GetSkipReason(), "");
    EXPECT_EQ(ReadBytes(other), "another");
}

// Nobody asked to delete the file that a create made, so its undo does not lose what the user wrote into it.
TEST_F(DeleteAssetPathsCommandTest, TheUndoOfACreateWithoutItsCopyDoesNotAskToDeleteWithoutUndo)
{
    std::ofstream(m_Root / "Staging", std::ios::binary) << "in the way";
    Editor::DeleteAssetPathsCommand undoOfCreate({m_File}, m_Assets.get(), m_Root / "Staging", {}, /*history=*/nullptr,
                                                 "Create Asset");
    EXPECT_EQ(undoOfCreate.TryRedo(), Editor::ReplayResult::Refused);
    EXPECT_FALSE(Editor::TestStubs::LastSceneViewNoticeAction().OnInvoke);
    EXPECT_EQ(ReadBytes(m_File), "single");
}

// The copy of an undone create is lost, and another file takes the name. The redo has nothing to put back, and the undo
// after it leaves that file alone.
TEST_F(DeleteAssetPathsCommandTest, TheUndoOfACreateWhoseCopyIsLostKeepsAnotherFileAtThePath)
{
    Editor::DeleteAssetPathsCommand undoOfCreate({m_File}, m_Assets.get(), m_Root / "Staging", {}, /*history=*/nullptr,
                                                 "Create Asset");
    ASSERT_EQ(undoOfCreate.TryRedo(), Editor::ReplayResult::Written);
    fs::remove_all(m_Root / "Staging");
    ASSERT_NO_FATAL_FAILURE(PutAnotherFileAt(m_File));
    EXPECT_EQ(undoOfCreate.TryUndo(), Editor::ReplayResult::PassedOver);

    const Editor::HistoryReplayScope agreed({.TakesEachChange = true});
    EXPECT_NE(undoOfCreate.TryRedo(), Editor::ReplayResult::Refused);
    EXPECT_EQ(ReadBytes(m_File), "another");
    EXPECT_NE(undoOfCreate.GetSkipReason(), "");
}

// Another program saves the new file and lets nobody read it at that moment. The undo says so and takes nothing,
// because it cannot see what it would take.
TEST_F(DeleteAssetPathsCommandTest, TheUndoOfACreateIsRefusedWhileTheFileCannotBeRead)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    Editor::UndoRedoService history;
    history.CommitAlreadyApplied(
        std::make_unique<Editor::CreateAssetFileCommand>("Create Asset", m_File, m_Assets.get()));
    {
        const HeldFile held(m_File, _SH_DENYRW);
        ASSERT_TRUE(held.IsHeld());
        EXPECT_FALSE(history.Undo());
    }
    ASSERT_TRUE(history.GetRefusal());
    EXPECT_NE(history.GetRefusal()->Text.find("'single.bin' cannot be read now."), std::string::npos)
        << history.GetRefusal()->Text;
    EXPECT_EQ(history.GetRefusal()->AnywayLabel, "");
    EXPECT_EQ(ReadBytes(m_File), "single");
    EXPECT_TRUE(history.Undo()) << history.GetLastError();
    EXPECT_FALSE(fs::exists(m_File));
#endif
}

// The user drags the file of a create to another folder, and another file takes its old name. The undo deletes the file
// of the create, and the redo brings it back to the folder that the user chose.
TEST_F(DeleteAssetPathsCommandTest, TheUndoOfACreateDeletesTheFileThatTheUserMoved)
{
    Editor::CreateAssetFileCommand create("Create Asset", m_File, m_Assets.get());
    const fs::path moved = m_Folder / "single.bin";
    ASSERT_NO_FATAL_FAILURE(MoveFile(m_File, moved));
    ASSERT_NO_FATAL_FAILURE(PutAnotherFileAt(m_File));
    ASSERT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_File), m_FileGuid) << "a GUID tells the two files apart now";

    EXPECT_EQ(create.TryUndo(), Editor::ReplayResult::Written);
    EXPECT_FALSE(fs::exists(moved));
    EXPECT_EQ(ReadBytes(m_File), "another");
    EXPECT_EQ(create.TryRedo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(moved), "single");
    EXPECT_EQ(ReadBytes(m_File), "another");
}

// Another program keeps the old file under another extension when it saves, and writes a new file at the path. That one
// is the asset, so the undo of the create deletes it when the user agrees.
TEST_F(DeleteAssetPathsCommandTest, TheUndoOfACreateDeletesTheFileThatASaveMadeAgain)
{
    Editor::CreateAssetFileCommand create("Create Asset", m_File, m_Assets.get());
    const fs::path kept = m_AssetsDir / "single.bin~";
    ASSERT_NO_FATAL_FAILURE(MoveFile(m_File, kept));
    ASSERT_NO_FATAL_FAILURE(PutAnotherFileAt(m_File));

    const Editor::HistoryReplayScope agreed({.TakesEachChange = true});
    EXPECT_EQ(create.TryUndo(), Editor::ReplayResult::Written);
    EXPECT_FALSE(fs::exists(m_File));
    EXPECT_EQ(ReadBytes(kept), "single");
}

// A rename of the folder that has the file of a create, and a rename that changes only the letter case. The undo deletes
// the file, and the redo brings it back under the new name.
TEST_F(DeleteAssetPathsCommandTest, TheReplaysOfACreateFindTheFileInARenamedFolderAndInANewLetterCase)
{
    struct NewName
    {
        fs::path Created;
        fs::path From;
        fs::path To;
        fs::path Moved;
    };
    const fs::path folder = m_AssetsDir / "Renamed";
    const fs::path upper = m_AssetsDir / "SINGLE.bin";
    for (const NewName& change :
         {NewName{m_FolderFile, m_Folder, folder, folder / "inner.bin"}, NewName{m_File, m_File, upper, upper}})
    {
        SCOPED_TRACE(PathToUtf8(change.Moved));
        Editor::CreateAssetFileCommand create("Create Asset", change.Created, m_Assets.get());
        ASSERT_NO_FATAL_FAILURE(MoveFile(change.From, change.To));
        EXPECT_EQ(create.TryUndo(), Editor::ReplayResult::Written);
        EXPECT_FALSE(fs::exists(change.Moved));
        EXPECT_EQ(create.TryRedo(), Editor::ReplayResult::Written);
        const auto hasTheNewName = [&change](const fs::directory_entry& entry) { return entry.path() == change.Moved; };
        EXPECT_TRUE(std::ranges::any_of(fs::directory_iterator(change.Moved.parent_path()), hasTheNewName));
    }
}

// The file of a create is deleted, or its folder is. Another file gets its path then and gives it back. After the undo of
// the delete, the undo of the create deletes its own file and keeps the other one.
TEST_F(DeleteAssetPathsCommandTest, TheUndoOfACreateKeepsAFileThatHadThePathWhileItsOwnWasDeleted)
{
    const fs::path other = m_AssetsDir / "other.bin";
    ASSERT_NO_FATAL_FAILURE(PutAnotherFileAt(other));
    for (const auto& [created, deleted] : {std::pair{m_File, m_File}, std::pair{m_FolderFile, m_Folder}})
    {
        SCOPED_TRACE(PathToUtf8(deleted));
        Editor::CreateAssetFileCommand create("Create Asset", created, m_Assets.get());
        auto removal = MakeCommand({deleted});
        removal->Do();
        ASSERT_FALSE(fs::exists(created));
        const bool isInNewFolder = fs::create_directories(created.parent_path());
        ASSERT_NO_FATAL_FAILURE(MoveFile(other, created));
        ASSERT_NO_FATAL_FAILURE(MoveFile(created, other));
        if (isInNewFolder)
            fs::remove(created.parent_path());

        ASSERT_EQ(removal->TryUndo(), Editor::ReplayResult::Written);
        EXPECT_EQ(create.TryUndo(), Editor::ReplayResult::Written);
        EXPECT_FALSE(fs::exists(created));
        EXPECT_EQ(ReadBytes(other), "another");
    }
}

// While the file is deleted, another file takes its path and goes to a third one. The undo brings the deleted file back
// to its own path. The user then drags it to another folder, and the redo deletes it there.
TEST_F(DeleteAssetPathsCommandTest, ARedoOfADeleteFindsTheFileThatTheUserMoved)
{
    const fs::path other = m_AssetsDir / "other.bin";
    const fs::path moved = m_Folder / "single.bin";
    auto command = MakeCommand({m_File});
    command->Do();
    ASSERT_NO_FATAL_FAILURE(PutAnotherFileAt(m_File));
    ASSERT_NO_FATAL_FAILURE(MoveFile(m_File, other));

    ASSERT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_File), "single");
    ASSERT_NO_FATAL_FAILURE(MoveFile(m_File, moved));
    EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Written);
    EXPECT_FALSE(fs::exists(moved));
    EXPECT_EQ(ReadBytes(other), "another");
}

// A delete of a folder on a network drive stops in the middle, and the folder takes no new file, so what is gone cannot
// come back into it. The full copy then outlives the step. The notice speaks for the folder and not for the file, which
// is as before.
TEST_F(DeleteAssetPathsCommandTest, AFailedDeleteThatCannotPutAFileBackKeepsTheFullCopy)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    const fs::path onNetwork = EditorTesting::NetworkPathOf(m_Folder);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    FillFolder();
    auto command = MakeCommand({m_File, onNetwork});
    {
        const HeldFile held(m_File, _SH_DENYWR);
        const HeldFile heldInFolder(m_FolderFile, _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld() && heldInFolder.IsHeld());
        const ScopedNewFilesDenied denied(m_Folder);
        ASSERT_TRUE(denied.IsDenied());
        command->Do();
    }
    ASSERT_FALSE(fs::exists(BesideInner().front())) << "the removal took nothing, so this run shows no loss";
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("\"Folder\" was not deleted")) << notice;
    EXPECT_TRUE(notice.ends_with("then undo. The Log names both paths that were not deleted.")) << notice;
    command.reset();
    const fs::path staged = m_Root / "Staging" / "1_Folder";
    EXPECT_EQ(ReadBytes(staged / "inner.bin"), "inner");
    for (const fs::path& file : BesideInner())
        EXPECT_EQ(ReadBytes(staged / file.filename()), "beside") << file;
#endif
}

// As above, and the user then undoes. The undo puts the rest of the folder back when the folder takes files again, and
// it does not take a file that somebody put there since for the deleted one.
TEST_F(DeleteAssetPathsCommandTest, AnUndoPutsBackWhatAFailedDeleteCouldNot)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    FillFolder();
    const fs::path gone = BesideInner().front();
    const fs::path onNetwork = EditorTesting::NetworkPathOf(m_Folder);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    auto command = MakeCommand({onNetwork});
    {
        const ScopedNewFilesDenied denied(m_Folder);
        ASSERT_TRUE(denied.IsDenied());
        {
            const HeldFile held(m_FolderFile, _SH_DENYWR);
            ASSERT_TRUE(held.IsHeld());
            command->Do();
        }
        ASSERT_FALSE(fs::exists(gone)) << "the removal took nothing, so this run shows nothing";
        EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Refused);
        ASSERT_FALSE(fs::exists(gone));
    }
    std::ofstream(gone, std::ios::binary) << "imported";
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Refused);
    EXPECT_EQ(ReadBytes(gone), "imported");
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("\"a_first.bin\" back, because something else is at its path"), std::string::npos) << notice;

    ASSERT_TRUE(fs::remove(gone));
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    for (const fs::path& file : BesideInner())
        EXPECT_EQ(ReadBytes(file), "beside") << file;
    EXPECT_TRUE(fs::is_directory(m_Folder / "nothing"));
    EXPECT_FALSE(fs::exists(m_Root / "Staging" / "0_Folder"));
#endif
}

// The folder of the step is on another drive than the file here. A move that copies the file there reports no error on
// Windows when the file stays, as a loaded library does.
TEST_F(DeleteAssetPathsCommandTest, ALoadedLibraryOnANetworkDriveIsNotReportedAsDeleted)
{
#ifndef _WIN32
    GTEST_SKIP() << "only Windows keeps a library that is loaded";
#else
    const fs::path library = m_AssetsDir / "library.dll";
    const fs::path onNetwork = EditorTesting::NetworkPathOf(library.parent_path());
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    fs::copy_file(fs::path(_wgetenv(L"SystemRoot")) / "System32" / "version.dll", library);
    HINSTANCE__* const loaded = LoadLibraryW(library.c_str());
    ASSERT_NE(loaded, nullptr);
    auto command = MakeCommand({onNetwork / library.filename()});
    EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Refused);
    FreeLibrary(loaded);
    EXPECT_TRUE(fs::exists(library));
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("\"library.dll\" was not deleted")) << notice;
#endif
}

// A program reads the file and permits the delete. The file goes when that program closes it, so the undo must have its
// copy. The folder of the step is on another drive.
TEST_F(DeleteAssetPathsCommandTest, AFileThatSomebodyReadsOnANetworkDriveKeepsItsCopy)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const fs::path onNetwork = EditorTesting::NetworkPathOf(m_File);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    auto command = MakeCommand({onNetwork});
    {
        const SharedFileReader reader(m_File);
        ASSERT_TRUE(reader.IsOpen());
        EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Written);
    }
    EXPECT_FALSE(fs::exists(m_File));
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_File), "single");
#endif
}

// Another program saves the file after its copy is made and before it is deleted. On a drive without a trash the undo
// has that save too, also after a redo.
TEST_F(DeleteAssetPathsCommandTest, AnUndoOnANetworkDriveHasASaveThatCameAfterTheCopy)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const fs::path onNetwork = EditorTesting::NetworkPathOf(m_File);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    // The second path of the step reports its delete before the first one goes.
    std::string save;
    const auto handle = m_Assets->GetEventDispatcher().AddCallback(
        [this, &save](const AssetEvent& event)
        {
            if (event.EventType == AssetEventType::AssetDestroyed && event.AssetGuid == m_FolderFileGuid)
                std::ofstream(m_File, std::ios::binary) << save;
        });
    Editor::DeleteAssetPathsCommand command({onNetwork, m_Folder}, m_Assets.get(),
                                            EditorTesting::NetworkPathOf(m_Root) / "Staging", {});
    for (const char* text : {"first save", "second save"})
    {
        SCOPED_TRACE(text);
        save = text;
        EXPECT_EQ(command.TryRedo(), Editor::ReplayResult::Written);
        EXPECT_FALSE(fs::exists(m_File));
        EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Written);
        EXPECT_EQ(ReadBytes(m_File), text);
        EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    }
    m_Assets->GetEventDispatcher().RemoveCallback(handle);
#endif
}

// Another person renames the folder after its copy is made. That is no failed delete: the folder does not come back
// beside the renamed one, no notice says that it stays, and the undo has its copy.
TEST_F(DeleteAssetPathsCommandTest, AFolderOnANetworkDriveThatIsRenamedAfterTheCopyDoesNotComeBack)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const fs::path onNetwork = EditorTesting::NetworkPathOf(m_Folder);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    const fs::path renamed = m_AssetsDir / "Stones";
    const auto handle = m_Assets->GetEventDispatcher().AddCallback(
        [this, &renamed](const AssetEvent& event)
        {
            if (event.EventType == AssetEventType::AssetDestroyed && event.AssetGuid == m_FileGuid)
                fs::rename(m_Folder, renamed);
        });
    Editor::TestStubs::LastSceneViewNotice().clear();
    Editor::DeleteAssetPathsCommand command({onNetwork, m_File}, m_Assets.get(),
                                            EditorTesting::NetworkPathOf(m_Root) / "Staging", {});
    EXPECT_EQ(command.TryRedo(), Editor::ReplayResult::Written);
    m_Assets->GetEventDispatcher().RemoveCallback(handle);
    EXPECT_FALSE(fs::exists(m_Folder));
    EXPECT_EQ(ReadBytes(renamed / "inner.bin"), "inner");
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "");

    EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
#endif
}

// A program has a file of the folder open, and Windows does not move such a folder. It stays as the other person left
// it after the copy: a save stays, and a renamed file does not come back under its old name.
TEST_F(DeleteAssetPathsCommandTest, AFolderWithAnOpenFileOnANetworkDriveStaysAsAnotherPersonLeftIt)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    const fs::path onNetwork = EditorTesting::NetworkPathOf(m_Folder);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    FillFolder();
    const fs::path saved = BesideInner().front();
    const fs::path oldName = BesideInner().back();
    const auto handle = m_Assets->GetEventDispatcher().AddCallback(
        [this, &saved, &oldName](const AssetEvent& event)
        {
            if (event.EventType != AssetEventType::AssetDestroyed || event.AssetGuid != m_FileGuid)
                return;
            std::ofstream(saved, std::ios::binary) << "saved";
            fs::rename(oldName, m_Folder / "renamed.bin");
        });
    Editor::DeleteAssetPathsCommand command({onNetwork, m_File}, m_Assets.get(),
                                            EditorTesting::NetworkPathOf(m_Root) / "Staging", {});
    {
        const HeldFile held(m_FolderFile, _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        EXPECT_EQ(command.TryRedo(), Editor::ReplayResult::Written);
    }
    m_Assets->GetEventDispatcher().RemoveCallback(handle);
    EXPECT_FALSE(fs::exists(m_File));
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
    EXPECT_EQ(ReadBytes(saved), "saved");
    EXPECT_FALSE(fs::exists(oldName));
    EXPECT_EQ(ReadBytes(m_Folder / "renamed.bin"), "beside");
    EXPECT_FALSE(fs::exists(m_Root / "Staging" / "0_Folder"));
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("\"Folder\" was not deleted, because the system does not move it to the copies for "
                                   "the undo ("))
        << notice;
#endif
}

// The delete of the folder fails, and another program deletes the folder a moment later. The copy is the only one then,
// so it stays, and the undo brings the folder back.
TEST_F(DeleteAssetPathsCommandTest, AFolderOnANetworkDriveThatGoesAfterItsFailedDeleteKeepsItsCopy)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    const fs::path onNetwork = EditorTesting::NetworkPathOf(m_Folder);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    const HeldFile held(m_File, _SH_DENYWR);
    HeldFile heldInFolder(m_FolderFile, _SH_DENYWR);
    ASSERT_TRUE(held.IsHeld() && heldInFolder.IsHeld());
    // The delete announces that the file stays before it looks at the folder.
    const auto handle = m_Assets->GetEventDispatcher().AddCallback(
        [this, &heldInFolder](const AssetEvent& event)
        {
            if (event.EventType != AssetEventType::AssetCreated || event.AssetGuid != m_FileGuid)
                return;
            heldInFolder.Release();
            fs::remove_all(m_Folder);
        });
    Editor::DeleteAssetPathsCommand command({m_File, onNetwork}, m_Assets.get(),
                                            EditorTesting::NetworkPathOf(m_Root) / "Staging", {});
    EXPECT_EQ(command.TryRedo(), Editor::ReplayResult::Written);
    m_Assets->GetEventDispatcher().RemoveCallback(handle);
    EXPECT_EQ(ReadBytes(m_File), "single");
    ASSERT_FALSE(fs::exists(m_Folder)) << "nothing deleted the folder, so this run shows nothing";

    EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(m_FolderFile), "inner");
#endif
}

// Windows has no Recycle Bin for a network drive. Each delete there says so, also when no Scene View is on screen and
// when another path of the step was not deleted. The undo takes the notice away.
TEST(DeleteAssetPathsCommandNetworkTest, AFileOnANetworkDriveIsNotReportedAsInTheTrash)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const GameEngine::TestUtils::ScopedTempDir dir(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_no_trash"));
    const fs::path file = dir.Path() / "single.bin";
    std::ofstream(file, std::ios::binary) << "single";
    const fs::path onNetwork = EditorTesting::NetworkPathOf(file);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;

    CloseNotInTrashNotice();
    const fs::path heldPath = dir.Path() / "held.bin";
    std::ofstream(heldPath, std::ios::binary) << "held";
    std::string dialog;
    Editor::SetSceneViewNoticeDialog([&dialog](const std::string& title, const std::string& text,
                                               const Editor::SceneViewNoticeAction&,
                                               const Editor::SceneViewNoticeAction&)
                                     { dialog += title + ": " + text; });
    const std::string told = "Deleted, but not in the Recycle Bin: single.bin. Undo brings it back until the delete "
                             "leaves the Undo History, for example when you open another scene.";
    for (const bool isOnScreen : {true, false, true})
    {
        SCOPED_TRACE(isOnScreen);
        const Editor::TestStubs::ScopedSceneViewOnScreen sceneView(isOnScreen);
        dialog.clear();
        Editor::DeleteAssetPathsCommand command({onNetwork}, /*assets=*/nullptr, dir.Path() / "Staging", {});
        command.Do();
        EXPECT_FALSE(fs::exists(file));
        EXPECT_EQ(Editor::TestStubs::StandingNotInTrashNotice().Text, told);
        EXPECT_EQ(dialog, isOnScreen ? "" : "Not in the Recycle Bin: " + told);
        EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Written);
        EXPECT_EQ(ReadBytes(file), "single");
        EXPECT_EQ(Editor::TestStubs::StandingNotInTrashNotice().Text, "");
    }
    Editor::SetSceneViewNoticeDialog({});

    Editor::TestStubs::LastSceneViewNotice().clear();
    Editor::DeleteAssetPathsCommand command({heldPath, onNetwork}, /*assets=*/nullptr, dir.Path() / "Staging", {});
    {
        const HeldFile held(heldPath, _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        command.Do();
    }
    EXPECT_TRUE(Editor::TestStubs::LastSceneViewNotice().starts_with("\"held.bin\" was not deleted"));
    EXPECT_EQ(Editor::TestStubs::StandingNotInTrashNotice().Text, told);
    EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Written);

    {
        Editor::DeleteAssetPathsCommand refused({onNetwork}, /*assets=*/nullptr, dir.Path() / "Staging", {});
        refused.Do();
        std::ofstream(file, std::ios::binary) << "another";
        ASSERT_EQ(refused.TryUndo(), Editor::ReplayResult::Refused);
    }
    EXPECT_EQ(ReadBytes(dir.Path() / "Staging" / "0_single.bin"), "single");
    EXPECT_TRUE(
        Editor::TestStubs::StandingNotInTrashNotice().Text.starts_with("Undo could not bring back single.bin."));

    {
        Editor::DeleteAssetPathsCommand copyIsGone({onNetwork}, /*assets=*/nullptr, dir.Path() / "Emptied", {});
        copyIsGone.Do();
        ASSERT_TRUE(fs::remove(dir.Path() / "Emptied" / "0_single.bin"));
        EXPECT_EQ(copyIsGone.TryUndo(), Editor::ReplayResult::PassedOver);
    }
    EXPECT_NE(Editor::TestStubs::StandingNotInTrashNotice().Text.find("Deleted for good: single.bin."),
              std::string::npos);
    EXPECT_TRUE(fs::exists(dir.Path() / "Emptied")) << "a share that did not answer would lose its copies here";
#endif
}

// The undo brings a file back to another drive, which is a copy. Another program makes a file at its path meanwhile:
// its file stays, the undo is refused, and the copy of the deleted file stays for the next undo.
TEST(DeleteAssetPathsCommandNetworkTest, AFileThatComesDuringAnUndoOnANetworkDriveStays)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    using GameEngine::TestUtils::ActDuringCopy;
    const GameEngine::TestUtils::ScopedTempDir dir(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_undo_taken"));
    const fs::path file = dir.Path() / "Assets" / "single.bin";
    const std::string bytes(std::size_t{64} << 20, 's');
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
    const fs::path onNetwork = EditorTesting::NetworkPathOf(file);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;

    Editor::DeleteAssetPathsCommand command({onNetwork}, /*assets=*/nullptr, dir.Path() / "Staging", {});
    bool isMade = false;
    for (int attempt = 0; attempt < ActDuringCopy::kMostTries && !isMade; ++attempt)
    {
        ASSERT_EQ(command.TryRedo(), Editor::ReplayResult::Written);
        ActDuringCopy other(file.parent_path(),
                            [&file](const fs::path&) { return GameEngine::TestUtils::MakeNewFile(file, "another"); });
        const Editor::ReplayResult result = command.TryUndo();
        isMade = other.End();
        ASSERT_EQ(result, isMade ? Editor::ReplayResult::Refused : Editor::ReplayResult::Written);
    }
    if (!isMade)
        GTEST_SKIP() << "the share copies 64 MB before another thread sees the temporary file";
    EXPECT_EQ(ReadBytes(file), "another");
    ASSERT_TRUE(fs::remove(file));
    EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(fs::file_size(file), bytes.size());
    CloseNotInTrashNotice();
#endif
}

// No copy can be made, as on a full disk, and the user deletes the file of a network drive without one. Nothing has the
// file then, and the notice says so.
TEST(DeleteAssetPathsCommandNetworkTest, ADeleteWithoutUndoSaysThatTheFileIsGoneForGood)
{
#ifndef _WIN32
    GTEST_SKIP() << "the network drives of Windows";
#else
    const GameEngine::TestUtils::ScopedTempDir dir(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_no_copy"));
    const fs::path file = dir.Path() / "single.bin";
    std::ofstream(file, std::ios::binary) << "single";
    const fs::path onNetwork = EditorTesting::NetworkPathOf(file);
    if (onNetwork.empty())
        GTEST_SKIP() << kNetworkNeedsShare;
    std::ofstream(dir.Path() / "Staging", std::ios::binary) << "in the way";
    Editor::DeleteAssetPathsCommand command({onNetwork}, /*assets=*/nullptr, dir.Path() / "Staging", {});
    command.Do();
    ASSERT_EQ(ReadBytes(file), "single");

    const Editor::TestStubs::RecordedNoticeAction offer = Editor::TestStubs::LastSceneViewNoticeAction();
    ASSERT_TRUE(offer.OnInvoke) << Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(offer.Tooltip.find("the Recycle Bin can be without it"), std::string::npos) << offer.Tooltip;
    CloseNotInTrashNotice();
    offer.OnInvoke();
    EXPECT_FALSE(fs::exists(file));
    EXPECT_EQ(Editor::TestStubs::StandingNotInTrashNotice().Text,
              "Deleted for good: single.bin. Neither the Recycle Bin nor Undo has it.");
    CloseNotInTrashNotice();
#endif
}

// Past 260 characters a plain Windows path does not reach a file. The copy of a file has a longer path than the file.
TEST(DeleteAssetPathsCommandPathLengthTest, AFileWithALongPathOrALongPathOfItsCopyComesBack)
{
    const GameEngine::TestUtils::ScopedDeepTempDir dir("ge_delete_long_path");
    const fs::path staging = GameEngine::TestUtils::FolderOfLength(dir.Path(), 270);
    const fs::path deepFolder = GameEngine::TestUtils::FolderOfLength(dir.Path() / "Deep", 270);
    fs::create_directories(FileSystem::ExtendedLengthPath(deepFolder));
    for (const fs::path& file : {dir.Path() / "single.bin", deepFolder / "single.bin"})
    {
        SCOPED_TRACE(PathToUtf8(file));
        std::ofstream(FileSystem::ExtendedLengthPath(file), std::ios::binary) << "single";
        {
            Editor::DeleteAssetPathsCommand command({file}, /*assets=*/nullptr, staging, {});
            command.Do();
            EXPECT_FALSE(IsThere(file));
            EXPECT_TRUE(IsThere(staging / "0_single.bin"));

            EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Written);
            EXPECT_EQ(ReadBytes(FileSystem::ExtendedLengthPath(file)), "single");
            command.Redo();
            EXPECT_FALSE(IsThere(file));
        }
        EXPECT_FALSE(IsThere(staging)) << "the copy stays on the disk after the step";
    }
}

// A folder with a file past 260 characters, while another program holds a file beside it. A delete that cannot take
// the folder leaves no copy in staging, and an undo that stops in the middle leaves no part of the folder.
TEST(DeleteAssetPathsCommandPathLengthTest, ADeepFolderLeavesNoPartWhenItsDeleteOrUndoFails)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    const GameEngine::TestUtils::ScopedDeepTempDir dir("ge_delete_deep_folder");
    const fs::path folder = dir.Path() / "Folder";
    const fs::path deep = GameEngine::TestUtils::FolderOfLength(folder / "a_first", 280) / "deep.bin";
    fs::create_directories(FileSystem::ExtendedLengthPath(deep.parent_path()));
    std::ofstream(FileSystem::ExtendedLengthPath(deep), std::ios::binary) << "deep";
    std::ofstream(folder / "inner.bin", std::ios::binary) << "inner";
    const fs::path staged = dir.Path() / "Staging" / "0_Folder";
    Editor::DeleteAssetPathsCommand command({folder}, /*assets=*/nullptr, staged.parent_path(), {});
    {
        const HeldFile held(folder / "inner.bin", _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        command.Do();
    }
    EXPECT_EQ(ReadBytes(FileSystem::ExtendedLengthPath(deep)), "deep");
    EXPECT_FALSE(IsThere(staged));

    command.Do();
    ASSERT_FALSE(IsThere(folder));
    HeldFile held(staged / "inner.bin", _SH_DENYRW);
    ASSERT_TRUE(held.IsHeld());
    EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Refused);
    EXPECT_FALSE(IsThere(folder));
    held.Release();
    EXPECT_EQ(command.TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadBytes(FileSystem::ExtendedLengthPath(deep)), "deep");
#endif
}

// A delete of a link takes the link away, and the undo brings the same link back. What the link points at stays in its
// folder, and its assets stay registered: a folder of the project, a folder outside it, and a folder that is gone.
TEST_F(DeleteAssetPathsCommandTest, ADeleteOfALinkAndItsUndoLeaveWhatItPointsAt)
{
    const fs::path outside = m_Root / "Outside";
    fs::create_directories(outside);
    { std::ofstream(outside / "shared.bin", std::ios::binary) << "shared"; }
    const std::vector<fs::path> targets{m_Folder, outside, m_Root / "Gone"};
    for (const fs::path& target : targets)
    {
        SCOPED_TRACE(PathToUtf8(target));
        const fs::path link = m_AssetsDir / "Link";
        ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(link, target));
        std::vector<std::string> lines;
        auto command = MakeCommand({link});
        EXPECT_STREQ(command->GetName(), "Delete Link");

        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
            command->Do();
            Logger::Log::Flush();
        }
        EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(link), fs::path()) << "the link is still there";
#ifdef _WIN32
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "does not have it"), 0u)
            << "the link did not go to the Recycle Bin";
#endif
        command->Undo();
        EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(link), target) << "the undo did not bring the link back";
        for (const char* name : {"shared.bin", "inner.bin"})
            EXPECT_TRUE(m_Assets->GetRegistry().GetAssetGUID(link / name).IsNull())
                << "the undo gave a file of the target a second GUID: " << name;
        command->Redo();
        EXPECT_FALSE(fs::exists(fs::symlink_status(link)));

        EXPECT_TRUE(fs::exists(m_FolderFile));
        EXPECT_TRUE(fs::exists(outside / "shared.bin"));
        EXPECT_FALSE(fs::exists(m_Root / "Gone"));
        EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_FolderFile), m_FolderFileGuid);
    }
}

// The delete of a folder link and its undo leave the GUID of an asset that was used through the link.
TEST_F(DeleteAssetPathsCommandTest, AnAssetUsedThroughALinkKeepsItsGuidOverADeleteAndItsUndo)
{
    const fs::path outside = m_Root / "Outside";
    fs::create_directories(outside);
    { std::ofstream(outside / "shared.bin", std::ios::binary) << "shared"; }
    const fs::path first = m_AssetsDir / "First";
    const fs::path link = m_AssetsDir / "Link";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(first, outside));
    AssetRegistry& registry = m_Assets->GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(first / "shared.bin"));
    const GUID guid = registry.GetAssetGUID(first / "shared.bin");
    ASSERT_FALSE(guid.IsNull());
    // After a rename the GUID is not the one that the path derives, so a new registration of the path would change it.
    ASSERT_NO_FATAL_FAILURE(MoveFile(first, link));
    ASSERT_EQ(registry.GetAssetGUID(link / "shared.bin"), guid);

    auto command = MakeCommand({link});
    command->Do();
    ASSERT_EQ(GameEngine::TestUtils::LinkTargetOf(link), fs::path());
    EXPECT_EQ(registry.GetAssetGUID(link / "shared.bin"), guid) << "the delete of the link dropped the asset behind it";
    command->Undo();
    ASSERT_EQ(GameEngine::TestUtils::LinkTargetOf(link), outside);
    EXPECT_EQ(registry.GetAssetGUID(link / "shared.bin"), guid);
}

// A link in a deleted folder is a link again after the undo, not a second copy of what it points at.
TEST_F(DeleteAssetPathsCommandTest, AnUndoOfAFolderBringsTheLinksInItBackAsLinks)
{
    const fs::path outside = m_Root / "Outside";
    fs::create_directories(outside);
    { std::ofstream(outside / "shared.bin", std::ios::binary) << "shared"; }
    const fs::path linked = m_Folder / "Linked";
    const fs::path missing = m_Folder / "Missing";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(linked, outside));
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(missing, m_Root / "Gone"));

    auto command = MakeCommand({m_Folder});
    command->Do();
    EXPECT_FALSE(fs::exists(m_Folder)) << "the folder was not deleted";
    EXPECT_TRUE(fs::exists(outside / "shared.bin")) << "the delete went through the link";
    command->Undo();

    EXPECT_TRUE(fs::exists(m_FolderFile));
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(linked), outside);
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(missing), m_Root / "Gone");
}

TEST_F(DeleteAssetPathsCommandTest, ADeleteOfALinkToAFileAndItsUndoLeaveTheFile)
{
    const fs::path link = m_AssetsDir / "link.bin";
    std::error_code linkError;
    fs::create_symlink(m_File, link, linkError);
    if (linkError)
        GTEST_SKIP() << GameEngine::TestUtils::kCannotMakeFileLink << linkError.message();

    auto command = MakeCommand({link});
    EXPECT_STREQ(command->GetName(), "Delete Link");
    command->Do();
    EXPECT_FALSE(fs::exists(fs::symlink_status(link)));
    command->Undo();

    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(link), m_File);
    EXPECT_TRUE(fs::exists(m_File));
    EXPECT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_File), m_FileGuid);
}

// A link that came to the path of a deleted folder is not the folder: the undo writes nothing through it and says so.
// When the path is free again, the same undo brings the folder back.
TEST_F(DeleteAssetPathsCommandTest, AnUndoDoesNotWriteThroughALinkAtItsPath)
{
    const fs::path outside = m_Root / "Outside";
    fs::create_directories(outside);
    { std::ofstream(outside / "inner.bin", std::ios::binary) << "newer"; }
    auto command = MakeCommand({m_File, m_Folder});
    command->Do();
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(m_Folder, outside));
    Editor::TestStubs::LastSceneViewNotice().clear();

    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Refused);
    std::string text;
    std::ifstream(outside / "inner.bin", std::ios::binary) >> text;
    EXPECT_EQ(text, "newer") << "the undo wrote through the link";
    EXPECT_EQ(GameEngine::TestUtils::LinkTargetOf(m_Folder), outside);
    EXPECT_FALSE(fs::exists(m_File)) << "a refused undo brings nothing back";
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("cannot put \"Folder\" back"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();

    ASSERT_TRUE(fs::remove(m_Folder));
    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_TRUE(fs::exists(m_File));
    EXPECT_TRUE(fs::exists(m_FolderFile));
}

// What an undo could not clear from staging goes before the next copy, so the copy of a redo writes through no link.
TEST_F(DeleteAssetPathsCommandTest, ARedoDoesNotWriteThroughALinkInItsStaging)
{
    const fs::path outside = m_Root / "Outside";
    fs::create_directories(outside);
    { std::ofstream(outside / "inner.bin", std::ios::binary) << "newer"; }
    auto command = MakeCommand({m_Folder});
    command->Do();
    command->Undo();
    ASSERT_TRUE(fs::exists(m_FolderFile));
    fs::create_directories(m_Root / "Staging"); // the undo took it away with its last copy
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(m_Root / "Staging" / "0_Folder", outside));

    command->Redo();
    std::string text;
    std::ifstream(outside / "inner.bin", std::ios::binary) >> text;
    EXPECT_EQ(text, "newer") << "the copy of the redo went through the link";
    EXPECT_FALSE(fs::exists(m_Folder));
    command->Undo();
    EXPECT_TRUE(fs::exists(m_FolderFile));
}

// Another program still holds a file of that copy, so the redo cannot clear it. A copy onto it would go through the
// link that is still in it, and the next undo would bring back a file that the user deleted. The redo is refused.
TEST_F(DeleteAssetPathsCommandTest, ARedoDoesNotCopyOntoACopyThatIsStillOpen)
{
#ifndef _WIN32
    GTEST_SKIP() << kHeldFileNeedsWindows;
#else
    const fs::path outside = m_Root / "Outside";
    fs::create_directories(outside);
    const auto write = [](const fs::path& file, const char* text) { std::ofstream(file, std::ios::binary) << text; };
    write(outside / "shared.bin", "outside");
    write(m_Folder / "a_held.bin", "held");
    const fs::path link = m_Folder / "z_link";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(link, outside));
    auto command = MakeCommand({m_Folder});
    command->Do();
    const fs::path staged = m_Root / "Staging" / "0_Folder";
    {
        const HeldFile held(staged / "a_held.bin", _SH_DENYWR);
        ASSERT_TRUE(held.IsHeld());
        ASSERT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
        ASSERT_TRUE(fs::exists(staged / "a_held.bin")) << "the undo cleared its copy, so this run shows nothing";
        fs::remove(m_Folder / "a_held.bin");
        fs::remove(link);
        fs::create_directories(link);
        write(link / "shared.bin", "inside");

        Editor::TestStubs::LastSceneViewNotice().clear();
        EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Refused);
        const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
        EXPECT_NE(notice.find("an older copy of \"a_held.bin\" is still there: "), std::string::npos) << notice;
        EXPECT_EQ(ReadBytes(link / "shared.bin"), "inside");
        EXPECT_EQ(ReadBytes(outside / "shared.bin"), "outside") << "the copy went through the link";
    }
    EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Written) << "the copy is closed now";
    EXPECT_FALSE(fs::exists(m_Folder));
#endif
}

// A path whose copy for the undo cannot be made stays. The user reads why, and the history gets no step.
TEST_F(DeleteAssetPathsCommandTest, ADeleteWithoutItsCopySaysWhyAndLeavesNoStep)
{
    // A file where the staging folder goes.
    { std::ofstream(m_Root / "Staging", std::ios::binary) << "taken"; }
    Editor::TestStubs::LastSceneViewNotice().clear();
    Editor::UndoRedoService history;
    history.Execute(MakeCommand({m_File, m_Folder}));

    EXPECT_TRUE(fs::exists(m_File));
    EXPECT_TRUE(fs::exists(m_FolderFile));
    EXPECT_EQ(history.GetUndoCount(), 0u);
    const std::string notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("\"single.bin\" was not deleted, because its copy for the undo could not be made ("))
        << notice;
    EXPECT_TRUE(notice.ends_with(" The Log names both paths that were not deleted.")) << notice;
}

// The delete of a link names the link and its target in a notice, and opens no dialog when no Scene View is on screen.
TEST_F(DeleteAssetPathsCommandTest, ADeletedLinkIsNamedInANoticeAndNotInADialog)
{
    const fs::path link = m_AssetsDir / "Link";
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(link, m_Folder));
    int dialogs = 0;
    Editor::SetSceneViewNoticeDialog([&dialogs](const std::string&, const std::string&,
                                                const Editor::SceneViewNoticeAction&,
                                                const Editor::SceneViewNoticeAction&) { ++dialogs; });
    Editor::TestStubs::SceneViewOnScreen() = false;
    Editor::TestStubs::LastSceneViewNotice().clear();

    MakeCommand({link})->Do();

    Editor::TestStubs::SceneViewOnScreen() = true;
    Editor::SetSceneViewNoticeDialog({});
    EXPECT_EQ(dialogs, 0);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "The link \"Link\" was deleted. What it points at stays: " + PathToNativeUtf8(m_Folder));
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

// A create at the name of a deleted file, while a scene still holds the deleted file's asset. Each path gives its GUID
// again, so the asset has to hold the new file: an edit would write the deleted content into it.
TEST_F(DeleteAssetPathsCommandTest, AFileCreatedAtTheNameOfADeletedOneIsReadFromItsOwnContent)
{
    const SharedPtr<Asset> heldByAScene = LoadFile();
    ASSERT_TRUE(heldByAScene != nullptr);
    FileWatchingService::GetInstance().StopWatching(); // the content is right before a watcher reports the file
    m_Assets->UnregisterAssetPath(m_File);
    fs::remove(m_File);

    AssetEventLog events(*m_Assets);
    const Editor::AssetFileResult created = Editor::CreateAssetFile(
        m_AssetsDir, "single", ".bin", [](const std::string&) { return std::string("the new file"); }, "Create File",
        nullptr, m_Assets.get());

    ASSERT_EQ(created.path, m_File);
    ASSERT_EQ(m_Assets->GetRegistry().GetAssetGUID(m_File), m_FileGuid);
    SharedPtr<Asset> asset = m_Assets->GetAsset(m_FileGuid);
    if (!asset)
        asset = m_Assets->LoadAssetAsync(m_FileGuid).get();
    ASSERT_TRUE(asset != nullptr);
    EXPECT_EQ(ContentOf(*asset), "the new file");
    EXPECT_EQ(ContentOf(*heldByAScene), "the new file") << "the scene's asset kept the content of the deleted file";
    EXPECT_EQ(events.Count(AssetEventType::AssetReloaded, m_FileGuid), 1);
}

// The same for a new file with no content, which no asset can read in place: the asset of the deleted file goes.
TEST_F(DeleteAssetPathsCommandTest, AnEmptyFileCreatedAtTheNameOfADeletedOneDropsTheOldAsset)
{
    ASSERT_TRUE(LoadFile() != nullptr);
    FileWatchingService::GetInstance().StopWatching();
    m_Assets->UnregisterAssetPath(m_File);
    fs::remove(m_File);

    const Editor::AssetFileResult created =
        Editor::CreateAssetFile(m_AssetsDir, "single", ".bin", [](const std::string&) { return std::string(); },
                                "Create File", nullptr, m_Assets.get());

    ASSERT_EQ(created.path, m_File);
    EXPECT_TRUE(m_Assets->GetAsset(m_FileGuid) == nullptr) << "the asset of the deleted file answers for the new one";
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

// A file named with a CJK letter and four Hebrew letters in a folder of four Hebrew letters, which no single-byte
// Windows code page holds together: delete removes it, undo puts it back under the same name, and redo removes it
// again. Through the code page, the name of its staged copy throws.
TEST_F(DeleteAssetPathsCommandTest, AFileNamedOutsideTheCodePageIsDeletedAndRestoredByItsName)
{
    const fs::path folder = m_Root / "Loose" / PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93");
    fs::create_directories(folder);
    const fs::path file = folder / PathFromUtf8("\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D.bin");
    std::ofstream(file, std::ios::binary) << "outside";
    Editor::DeleteAssetPathsCommand command({file}, /*assets=*/nullptr, m_Root / "StagingOutside", {});

    command.Do();
    EXPECT_FALSE(fs::exists(file));
    command.Undo();
    ASSERT_TRUE(fs::exists(file));
    std::ifstream restored(file, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(restored), std::istreambuf_iterator<char>()), "outside");
    restored.close();
    command.Redo();
    EXPECT_FALSE(fs::exists(file));
}
