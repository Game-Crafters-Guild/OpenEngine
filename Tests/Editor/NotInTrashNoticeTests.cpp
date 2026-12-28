// The notice about deleted files that the trash does not have: which files it names, how long it stays, and when it has
// its Undo button.
#include <gtest/gtest.h>

#include "SceneViewNoticeRecorder.h"

#include "Platform/Trash.h"
#include "UndoRedo/NotInTrashNotice.h"
#include "UndoRedo/UndoRedoService.h"

#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

// A delete whose files are only in the copy for its undo.
class DeleteStep final : public IEditorCommand
{
  public:
    DeleteStep(std::vector<std::filesystem::path> files, UndoRedoService& history, bool keepsCopies)
        : m_Files(std::move(files))
        , m_History(history)
        , m_KeepsCopies(keepsCopies)
    {
    }
    ~DeleteStep() override { NotInTrashNotice::OnStepGone(*this, m_KeepsCopies); }

    const char* GetName() const override { return "Delete"; }
    void Do() override { NotInTrashNotice::Add(*this, m_Files, &m_History); }
    void Undo() override { NotInTrashNotice::Remove(*this); }

  private:
    std::vector<std::filesystem::path> m_Files;
    UndoRedoService& m_History;
    bool m_KeepsCopies = false;
};

class OtherStep final : public IEditorCommand
{
  public:
    const char* GetName() const override { return "Other"; }
    void Do() override {}
    void Undo() override {}
};

class NotInTrashNoticeTest : public ::testing::Test
{
  protected:
    void SetUp() override { Close(); }
    void TearDown() override
    {
        m_History.reset();
        Close();
    }

    static const TestStubs::RecordedStandingNotice& Notice() { return TestStubs::StandingNotInTrashNotice(); }
    static void Close()
    {
        if (const std::function<void()> close = Notice().Second.OnInvoke)
            close();
    }
    static bool HasUndo() { return Notice().First.IsShown && Notice().First.IsShown(); }

    void Delete(std::vector<std::filesystem::path> files, bool keepsCopies = false)
    {
        m_History->Execute(std::make_unique<DeleteStep>(std::move(files), *m_History, keepsCopies));
    }

    std::unique_ptr<UndoRedoService> m_History = std::make_unique<UndoRedoService>();
};

} // namespace

// The notice names the files of each such delete, the first three by name. It stays through other steps, until the user
// closes it.
TEST_F(NotInTrashNoticeTest, TheNoticeNamesTheFilesUntilTheUserClosesIt)
{
    Delete({"Assets/a.png"});
    EXPECT_EQ(Notice().Text, std::format("Deleted, but not in {}: a.png. Undo brings it back until the delete leaves "
                                         "the Undo History, for example when you open another scene.",
                                         Platform::kTrashName));
    m_History->Execute(std::make_unique<OtherStep>());
    Delete({"Assets/b.png", "Assets/c.png", "Assets/d.png", "Assets/e.png"});
    EXPECT_EQ(Notice().Text, std::format("Deleted, but not in {}: a.png, b.png, c.png and 2 more. Undo brings them "
                                         "back until the delete leaves the Undo History, for example when you open "
                                         "another scene.",
                                         Platform::kTrashName));
    EXPECT_EQ(Notice().Second.Label, "Close");
    Notice().Second.OnInvoke();
    EXPECT_TRUE(Notice().Text.empty());
}

// The Undo button undoes the delete, so it shows only while the delete is the newest step. An undo from another place
// takes the files out of the notice, and a redo puts them in again.
TEST_F(NotInTrashNoticeTest, TheUndoButtonShowsWhileTheDeleteIsTheNewestStep)
{
    Delete({"Assets/a.png"});
    EXPECT_EQ(Notice().First.Label, "Undo");
    EXPECT_TRUE(HasUndo());
    m_History->Execute(std::make_unique<OtherStep>());
    EXPECT_FALSE(HasUndo());
    Notice().First.OnInvoke();
    EXPECT_EQ(m_History->GetUndoCount(), 2u) << "the button undid another step";
    m_History->Undo();
    ASSERT_TRUE(HasUndo());

    const std::function<void()> undo = Notice().First.OnInvoke;
    undo();
    EXPECT_EQ(m_History->GetUndoCount(), 0u);
    EXPECT_TRUE(Notice().Text.empty());
    m_History->Redo();
    EXPECT_NE(Notice().Text.find("a.png"), std::string::npos) << Notice().Text;
    EXPECT_TRUE(HasUndo());
}

// The delete of several commands is one step, and its Undo button undoes them all.
TEST_F(NotInTrashNoticeTest, ADeleteInAStepOfSeveralCommandsHasTheUndoButton)
{
    m_History->BeginCompound("Delete and more");
    Delete({"Assets/a.png"});
    m_History->Execute(std::make_unique<OtherStep>());
    m_History->EndCompound();
    ASSERT_EQ(m_History->GetUndoCount(), 1u);
    EXPECT_TRUE(HasUndo());
}

// The copies go with the history, for example when another scene opens. The notice stays and says that the files are
// gone.
TEST_F(NotInTrashNoticeTest, TheNoticeSaysWhenNoUndoBringsTheFilesBack)
{
    Delete({"Assets/a.png", "Assets/b.png"});
    m_History->Clear();
    EXPECT_EQ(Notice().Text, std::format("Deleted for good: a.png and b.png. Neither {} nor Undo has them.",
                                         Platform::kTrashName));
    EXPECT_FALSE(HasUndo());
    Delete({"Assets/c.png"});
    EXPECT_EQ(Notice().Text, std::format("Deleted, but not in {0}: c.png. Undo brings it back until the delete leaves "
                                         "the Undo History, for example when you open another scene. Deleted for good: "
                                         "a.png and b.png. Neither {0} nor Undo has them.",
                                         Platform::kTrashName));
}

// "Delete Without Undo" has no copy and no step. Its files are gone for good from the start, and an earlier delete
// keeps its Undo button.
TEST_F(NotInTrashNoticeTest, ADeleteWithoutACopyIsForGoodAndLeavesTheUndoButton)
{
    Delete({"Assets/a.png"});
    NotInTrashNotice::AddGoneForGood({"Assets/b.png"});
    EXPECT_EQ(Notice().Text, std::format("Deleted, but not in {0}: a.png. Undo brings it back until the delete leaves "
                                         "the Undo History, for example when you open another scene. Deleted for good: "
                                         "b.png. Neither {0} nor Undo has it.",
                                         Platform::kTrashName));
    EXPECT_TRUE(HasUndo());
}

// An undo that was refused leaves the copies in the project, also after the step left the history. The files are not
// gone then, and the notice does not say so.
TEST_F(NotInTrashNoticeTest, TheNoticeSaysWhenTheProjectKeepsTheCopies)
{
    Delete({"Assets/a.png"}, /*keepsCopies=*/true);
    m_History->Clear();
    EXPECT_EQ(Notice().Text,
              "Undo could not bring back a.png. The project keeps the copy, and the Log has the folder.");
    EXPECT_FALSE(HasUndo());
}

} // namespace GameEngine::Editor
