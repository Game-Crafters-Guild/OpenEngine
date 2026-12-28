// The user's notice for a source asset that the Editor could not save.

#include "Assets/SourceAssetSaveFailure.h"

#include "AssetCore/AssetSave.h"
#include "LogCapture.h"
#include "SceneViewNoticeRecorder.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr std::string_view kReadOnly = "the file is read-only; the file is as it was";
} // namespace

// A run of failed saves of one file shows one notice and logs each failure; a second file in a run of its own shows
// its own notice; after a good save the next failure shows a notice again.
TEST(SourceAssetSaveFailure, ARunOfFailedSavesOfOneFileShowsOneNotice)
{
    const std::filesystem::path file = std::filesystem::path("Assets") / "Run" / "Sparks.particlestack";
    const std::filesystem::path other = std::filesystem::path("Assets") / "Run" / "Smoke.particlestack";
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    std::vector<std::string> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
        Editor::ReportSourceAssetNotSaved("Particle Stack", file, Editor::SourceAssetSave::Edit, kReadOnly);
        Editor::ReportSourceAssetNotSaved("Particle Stack", file, Editor::SourceAssetSave::Edit, kReadOnly);
        Logger::Log::Flush();
    }
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Particle Stack: cannot write"), 2u);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("Sparks.particlestack"), std::string::npos) << notice;
    EXPECT_NE(notice.find("the file is read-only; the file is as it was. Make"), std::string::npos) << notice;
    EXPECT_NE(notice.find("Make the file writable"), std::string::npos) << notice;
    EXPECT_NE(notice.find("close any program that has it open"), std::string::npos) << notice;

    Editor::ReportSourceAssetNotSaved("Particle Stack", other, Editor::SourceAssetSave::Edit, kReadOnly);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 2u);
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Smoke.particlestack"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();

    Editor::NoteSourceAssetSaved(file);
    Editor::ReportSourceAssetNotSaved("Particle Stack", file, Editor::SourceAssetSave::Edit, kReadOnly);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 3u);
    Editor::NoteSourceAssetSaved(file);
    Editor::NoteSourceAssetSaved(other);
}

// A browser can lose the file after an ordinary failure, and only the notice of that save names its contents.
TEST(SourceAssetSaveFailure, ANewReasonInARunOfFailedSavesShowsANewNotice)
{
    const std::filesystem::path file = std::filesystem::path("Assets") / "Lost" / "Sparks.particlestack";
    const std::string lost = "I/O error; the file is empty or can no longer be read, and its newest contents are whole in "
                             "'Sparks.particlestack.ge-42-1-7.tmp' until it is read or saved again";
    const auto edit = Editor::SourceAssetSave::Edit;
    for (const bool hasResult : {false, true})
    {
        SCOPED_TRACE(hasResult ? "the result of a save" : "the reason of a write");
        const auto fail = [&](std::string_view reason)
        {
            if (hasResult)
                EXPECT_FALSE(Editor::TellSourceAssetSave("Particle Stack", file,
                                                         {SaveAnswer::WriteFailed, std::string(reason)}, edit));
            else
                Editor::ReportSourceAssetNotSaved("Particle Stack", file, edit, reason);
        };
        Editor::TestStubs::SceneViewNoticeCount() = 0;
        fail(kReadOnly);
        fail(kReadOnly);
        EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
        fail(lost);
        EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 2u);
        const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
        EXPECT_NE(notice.find(lost), std::string::npos) << notice;
        EXPECT_EQ(notice.find("as it was"), std::string::npos) << notice;
        EXPECT_NE(notice.find("make the edit again before you close the editor"), std::string::npos) << notice;
        Editor::NoteSourceAssetSaved(file);
    }
}

// The user waits for the result of a Save command, so each one that fails says why.
TEST(SourceAssetSaveFailure, EachFailedSaveCommandShowsANotice)
{
    const std::filesystem::path file = std::filesystem::path("Assets") / "Run" / "Player.cs";
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::ReportSourceAssetNotSaved("Script", file, Editor::SourceAssetSave::SaveCommand, kReadOnly);
    Editor::TestStubs::LastSceneViewNotice().clear();
    Editor::ReportSourceAssetNotSaved("Script", file, Editor::SourceAssetSave::SaveCommand, kReadOnly);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 2u);
    EXPECT_NE(Editor::TestStubs::LastSceneViewNotice().find("Player.cs"), std::string::npos)
        << Editor::TestStubs::LastSceneViewNotice();
    Editor::NoteSourceAssetSaved(file);
}
