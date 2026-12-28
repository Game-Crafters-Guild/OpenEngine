// The copies that the undo steps of an ended session left in a project are removed when the project opens again. The
// copies of a session that lives stay, and so does a copy that can be the only one of its file.
#include <gtest/gtest.h>

#include "FileSystem/FileSystem.h"
#include "FileSystem/ScopedFileLock.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "UndoRedo/DeleteAssetPathsCommand.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoRedo/UndoTrash/UndoTrash.h"
#include "UndoRedo/UndoTrash/UndoTrashSweep.h"

#include "../TestTempDir.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

// A project with one asset file, whose delete is an undo step of this session. An open of the project ends the session
// as a crash does: the step does not leave the history before it.
class UndoTrashTests : public ::testing::Test
{
  protected:
    UndoTrashTests()
    {
        std::filesystem::create_directories(m_File.parent_path());
        WriteFile("rock");
    }

    void WriteFile(const std::string& text) const { std::ofstream(m_File, std::ios::binary) << text; }

    static std::string ReadText(const std::filesystem::path& file)
    {
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    // The text of the deleted file in the folder `step`. The copy, or the file itself where there is no trash.
    static std::string TextInCopies(const std::filesystem::path& step)
    {
        const std::filesystem::path copy = step / "0_Rock.bin";
        return ReadText(std::filesystem::exists(copy) ? copy : step / "0-Rock.bin");
    }

    // The pool without workers runs the sweep before the call returns.
    void OpenProject() const
    {
        ::JobSystem::WorkStealingThreadPool pool(0);
        UndoTrashSweep(pool).OpenProject(m_Project.Path());
    }

    static std::filesystem::path LockOf(std::filesystem::path sessionFolder)
    {
        return sessionFolder += UndoTrash::kLockExtension;
    }

    const TestUtils::ScopedTempDir m_Project{TestUtils::MakeUniqueTempDirectory("undo_trash")};
    const std::filesystem::path m_File = m_Project.Path() / "Assets" / "Rock.bin";
    const std::filesystem::path m_Step = UndoTrash::NewStepFolder(m_File.parent_path());
    const std::filesystem::path m_Session = m_Step.parent_path();
    const std::filesystem::path m_Copy = m_Step / "0_Rock.bin";
    DeleteAssetPathsCommand m_Delete{{m_File}, /*assets=*/nullptr, m_Step, std::function<void(ReplayResult)>{}};
};

TEST_F(UndoTrashTests, TheOpenOfAProjectRemovesTheCopiesOfEndedSessions)
{
    m_Delete.Do();
    ASSERT_EQ(ReadText(m_Copy), "rock");
    OpenProject();
    EXPECT_FALSE(std::filesystem::exists(m_Session));
    EXPECT_FALSE(std::filesystem::exists(LockOf(m_Session)));
}

// Two editors have the project open. Each one holds the lock of its session, and its undo needs the copy.
TEST_F(UndoTrashTests, TheOpenOfAProjectLeavesTheCopiesOfASessionThatLives)
{
    m_Delete.Do();
    {
        const FileSystem::ScopedFileLock other(LockOf(m_Session), FileSystem::ScopedFileLock::Mode::Exclusive,
                                               /*wait=*/false);
        ASSERT_TRUE(other.HeldByAnotherHolder()) << "a sweep of another editor would take the copies of this session";
    }
    UndoTrash::StartSession(m_Project.Path());
    {
        const FileSystem::ScopedFileLock lives(LockOf(m_Session));
        ASSERT_TRUE(lives.IsLocked());
        OpenProject();
    }
    EXPECT_EQ(m_Delete.TryUndo(), ReplayResult::Written);
    EXPECT_EQ(ReadText(m_File), "rock");
    EXPECT_FALSE(std::filesystem::exists(m_Step)) << "a step without a copy keeps no folder";
}

// The user wanted the file back, and another file had its path.
TEST_F(UndoTrashTests, ACopyThatARefusedUndoNeedsStaysAfterItsSession)
{
    m_Delete.Do();
    WriteFile("another");
    ASSERT_EQ(m_Delete.TryUndo(), ReplayResult::Refused);
    OpenProject();
    EXPECT_EQ(ReadText(m_Copy), "rock");
}

// Something took the copy away during the undo, so the undo does not find it and is passed over. The copy comes back
// later: the user wanted it, so it stays.
TEST_F(UndoTrashTests, ACopyThatAnUndoDidNotFindStaysAfterItsSession)
{
    m_Delete.Do();
    const std::filesystem::path away = m_Project.Path() / "away";
    std::filesystem::rename(m_Copy, away);
    ASSERT_EQ(m_Delete.TryUndo(), ReplayResult::PassedOver);
    std::filesystem::rename(away, m_Copy);
    OpenProject();
    EXPECT_EQ(ReadText(m_Copy), "rock");
}

// A network drive does not answer during the undo, so nothing in the folder of the step can change. The drive answers
// again when the step leaves the history.
TEST_F(UndoTrashTests, ACopyOnADriveThatWasAwayDuringTheUndoStaysAfterItsSession)
{
    const std::filesystem::path step = UndoTrash::NewStepFolder(m_File.parent_path());
    {
        DeleteAssetPathsCommand removal({m_File}, /*assets=*/nullptr, step, std::function<void(ReplayResult)>{});
        removal.Do();
        const std::filesystem::path away = m_Project.Path() / "away";
        std::filesystem::rename(step, away);
        ASSERT_EQ(removal.TryUndo(), ReplayResult::PassedOver);
        std::filesystem::rename(away, step);
        ASSERT_TRUE(UndoTrash::IsLeftForSweep(step)) << "the undo reached the drive";
    }
    OpenProject();
    EXPECT_EQ(TextInCopies(step), "rock");
}

// The folder of a step can have both files. The copies stay then, until the step does not need them any more.
TEST_F(UndoTrashTests, AFolderWithANeededCopyStaysAlsoWhenItIsLeftForTheSweep)
{
    m_Delete.Do();
    ASSERT_TRUE(std::filesystem::exists(m_Step / UndoTrash::kLeftForSweepFile));
    ASSERT_TRUE(std::ofstream(m_Step / UndoTrash::kNeededFile));
    UndoTrash::LeaveForSweep(m_Step);
    EXPECT_TRUE(UndoTrash::IsLeftForSweep(m_Step)) << "a copy that is not needed any more keeps its folder";

    ASSERT_TRUE(std::ofstream(m_Step / UndoTrash::kNeededFile));
    OpenProject();
    EXPECT_EQ(ReadText(m_Copy), "rock");
}

#ifdef _WIN32
// Another program has the file open that leaves the folder for the sweep, so Windows does not remove it. A refused undo
// needs the copy: it stays when the project opens again.
TEST_F(UndoTrashTests, ACopyThatARefusedUndoNeedsStaysAlsoWhenTheMarkOfTheSweepCannotGo)
{
    m_Delete.Do();
    WriteFile("another");
    {
        const std::ifstream held(m_Step / UndoTrash::kLeftForSweepFile); // shares no delete
        ASSERT_TRUE(held.is_open());
        ASSERT_EQ(m_Delete.TryUndo(), ReplayResult::Refused);
    }
    ASSERT_TRUE(std::filesystem::exists(m_Step / UndoTrash::kLeftForSweepFile)) << "nothing held the file";
    OpenProject();
    EXPECT_EQ(ReadText(m_Copy), "rock");
}
#endif

// The Assets panel hears of a delete before the history has the step, and an exception of it ends the command.
TEST_F(UndoTrashTests, ADeleteWhoseListenerThrowsKeepsItsCopy)
{
    const std::filesystem::path step = UndoTrash::NewStepFolder(m_File.parent_path());
    UndoRedoService history;
    EXPECT_THROW(history.Execute(std::make_unique<DeleteAssetPathsCommand>(
                     std::vector<std::filesystem::path>{m_File}, /*assets=*/nullptr, step,
                     [](ReplayResult) { throw std::runtime_error("the panel"); })),
                 std::runtime_error);
    ASSERT_EQ(history.GetUndoCount(), 0u);
    ASSERT_FALSE(std::filesystem::exists(m_File));
    OpenProject();
    EXPECT_EQ(TextInCopies(step), "rock");
}

// The history keeps the step, but the delete did not end. So the end of the step does not take the copy.
TEST_F(UndoTrashTests, ARedoWhoseListenerThrowsKeepsItsCopy)
{
    const std::filesystem::path step = UndoTrash::NewStepFolder(m_File.parent_path());
    {
        int replays = 0;
        DeleteAssetPathsCommand removal({m_File}, /*assets=*/nullptr, step,
                                        [&replays](ReplayResult)
                                        {
                                            if (++replays == 3)
                                                throw std::runtime_error("the panel");
                                        });
        removal.Do();
        ASSERT_EQ(removal.TryUndo(), ReplayResult::Written);
        EXPECT_THROW((void)removal.TryRedo(), std::runtime_error);
        ASSERT_FALSE(std::filesystem::exists(m_File));
    }
    OpenProject();
    EXPECT_EQ(TextInCopies(step), "rock");
}

// One allocation of a delete fails, each in its turn, until the history has the step. The file is at its path or its
// copy stays.
TEST_F(UndoTrashTests, ADeleteThatTheHistoryDoesNotGetLosesNoFile)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    bool isDenied = true;
    for (std::uint32_t allocation = 1; isDenied; ++allocation)
    {
        SCOPED_TRACE("allocation " + std::to_string(allocation));
        WriteFile("rock");
        const std::filesystem::path step = UndoTrash::NewStepFolder(m_File.parent_path());
        auto removal = std::make_unique<DeleteAssetPathsCommand>(std::vector<std::filesystem::path>{m_File},
                                                                 /*assets=*/nullptr, step,
                                                                 std::function<void(ReplayResult)>{});
        UndoRedoService history;
        {
            const Memory::Testing::ScopedAllocationFault fault(0, allocation, Memory::Testing::FaultRepeat::Once);
            try
            {
                history.Execute(std::move(removal));
            }
            catch (const std::bad_alloc&)
            {
            }
            isDenied = fault.Fired();
        }
        if (history.GetUndoCount() != 0)
            continue;
        OpenProject();
        ASSERT_EQ(std::filesystem::exists(m_File) ? ReadText(m_File) : TextInCopies(step), "rock");
    }
}

// The memory ends at each allocation of a step that leaves the history. The program goes on, a copy that a refused undo
// needs stays, and the others go with the next open of the project at the latest.
TEST_F(UndoTrashTests, AStepThatLeavesTheHistoryWithoutMemoryLosesNoNeededCopy)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    for (const bool isNeeded : {false, true})
    {
        bool isDenied = true;
        for (std::uint32_t allocation = 1; isDenied; ++allocation)
        {
            SCOPED_TRACE(std::string(isNeeded ? "needed" : "for the undo only") + ", allocation " +
                         std::to_string(allocation));
            WriteFile("rock");
            const std::filesystem::path step = UndoTrash::NewStepFolder(m_File.parent_path());
            std::optional<DeleteAssetPathsCommand> removal(std::in_place, std::vector<std::filesystem::path>{m_File},
                                                           /*assets=*/nullptr, step,
                                                           std::function<void(ReplayResult)>{});
            removal->Do();
            if (isNeeded)
            {
                WriteFile("another");
                ASSERT_EQ(removal->TryUndo(), ReplayResult::Refused);
            }
            {
                const Memory::Testing::ScopedAllocationFault fault(0, allocation, Memory::Testing::FaultRepeat::Every);
                removal.reset();
                isDenied = fault.Fired();
            }
            OpenProject();
            ASSERT_EQ(std::filesystem::exists(step), isNeeded);
            if (isNeeded)
                ASSERT_EQ(ReadText(step / "0_Rock.bin"), "rock");
        }
    }
}

// The copy of an undone create goes with its session as long as nobody wrote into the file. After that it can be the
// only copy of the work, which the user agreed to take away only up to a redo. That holds also when the size and the
// write time are the same, as after a save of a second browser tab.
TEST_F(UndoTrashTests, TheCopyOfAnUndoneCreateStaysOnlyWhenSomebodyWroteIntoTheFile)
{
    const HistoryReplayScope agreed({.TakesEachChange = true});
    for (const char* text : {"rock", "rock with moss", "sand"})
    {
        SCOPED_TRACE(text);
        WriteFile("rock");
        const std::filesystem::file_time_type created = std::filesystem::last_write_time(m_File);
        const std::filesystem::path step = UndoTrash::NewStepFolder(m_File.parent_path());
        DeleteAssetPathsCommand undoOfCreate({m_File}, /*assets=*/nullptr, step, std::function<void(ReplayResult)>{},
                                             /*history=*/nullptr, "Create Rock");
        undoOfCreate.Do();
        ASSERT_EQ(undoOfCreate.TryUndo(), ReplayResult::Written) << "the redo of the create";
        WriteFile(text);
        std::filesystem::last_write_time(m_File, created);
        undoOfCreate.Do();
        ASSERT_FALSE(std::filesystem::exists(m_File));
        ASSERT_TRUE(std::filesystem::exists(step));
        OpenProject();
        EXPECT_EQ(std::filesystem::exists(step), std::string(text) != "rock");
    }
}

} // namespace
} // namespace GameEngine::Editor
