// A project acquisition is a job of its "Project acquisition" channel: a clone, a
// download or a template copy holds no compute worker. A zip source extracts the
// archive, or only the folder its manifest path names. An acquisition deletes no
// file and no folder that it did not make.

#include <gtest/gtest.h>

#include "../Assets/GitFolder.h"
#include "../TestLinks.h"
#include "../UnreadableFolder.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "LoopbackServer.h"
#include "Projects/ProjectAcquisition.h"
#include "ScopedEditorUserDataRoot.h"
#include "TestZipArchive.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using GameEngine::Editor::ProjectAcquireRequest;
using GameEngine::Editor::ProjectAcquireState;
using GameEngine::Editor::ProjectAcquireStatus;
using GameEngine::Editor::ProjectAcquisition;
using GameEngine::Editor::ProjectCatalogSource;
using GameEngine::Editor::ProjectSourceType;

namespace
{

constexpr std::chrono::seconds kAcquisitionTimeout{60};
constexpr const char* kFolderIsNotEmpty =
    "The destination folder is not empty. Choose another name or another location.";
constexpr std::chrono::milliseconds kPollInterval{1};

// Polls until the acquisition leaves Running or kAcquisitionTimeout passes.
ProjectAcquireStatus WaitForAcquisition(ProjectAcquisition& acquisition)
{
    ProjectAcquireStatus status;
    const auto deadline = std::chrono::steady_clock::now() + kAcquisitionTimeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (acquisition.Poll(status) && status.State != ProjectAcquireState::Running)
            break;
        std::this_thread::sleep_for(kPollInterval);
    }
    return status;
}

// Acquires `source` as `destination`. An archive on disk takes the place of the download.
ProjectAcquireStatus AcquireAs(const fs::path& destination, const ProjectCatalogSource& source,
                               const fs::path& archiveOnDisk = {})
{
    JobSystem::WorkStealingThreadPool pool(1);
    ProjectAcquisition acquisition(pool);
    ProjectAcquireRequest request;
    request.Entry.Id = "source";
    request.Entry.Name = "Source";
    request.Entry.Source = source;
    request.LocalArchivePath = archiveOnDisk;
    request.Destination = destination;
    request.DisplayName = "Acquired";
    if (!acquisition.Start(request))
        return {};
    return WaitForAcquisition(acquisition);
}

// Acquires the archive's innerRoot folder as `destination`, through the
// Import -> Archive path (a .zip already on disk).
ProjectAcquireStatus AcquireLocalZipAs(const fs::path& destination, const fs::path& zipFile,
                                       const std::string& innerRoot)
{
    ProjectCatalogSource source;
    source.Type = ProjectSourceType::Zip;
    source.Path = innerRoot;
    return AcquireAs(destination, source, zipFile);
}

ProjectAcquireStatus AcquireLocalZip(const fs::path& root, const fs::path& zipFile,
                                     const std::string& innerRoot)
{
    return AcquireLocalZipAs(root / "projects" / "Acquired", zipFile, innerRoot);
}

// True when path::string() throws for file, as on Windows when the active code page cannot spell
// its name.
bool PathStringThrows(const fs::path& file)
{
    try
    {
        (void)file.string();
    }
    catch (const std::exception&)
    {
        return true;
    }
    return false;
}

fs::path MakeScratchRoot()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() / ("ge_acquisition_" + std::to_string(stamp));
    fs::create_directories(root / "user");
    return root;
}

} // namespace

// With the pool's only compute worker held, a template copy still completes.
TEST(ProjectAcquisition, AnAcquisitionHoldsNoComputeWorker)
{
    const fs::path root = MakeScratchRoot();
    fs::create_directories(root / "templates" / "empty" / "Assets");
    {
        std::ofstream file(root / "templates" / "empty" / "Assets" / "readme.txt");
        file << "template";
    }
    const ScopedEditorUserDataRoot userDataRoot(root / "user");

    // Declared before the pool: the job can still be inside set_value() after the wait returns.
    std::promise<void> workerHeld;
    JobSystem::WorkStealingThreadPool pool(1);
    std::promise<void> release;
    JobSystem::TaskHandle held = pool.Submit([&workerHeld, released = release.get_future().share()]() {
        workerHeld.set_value();
        released.wait();
    });
    workerHeld.get_future().wait();

    ProjectAcquireStatus status;
    {
        ProjectAcquisition acquisition(pool);
        ProjectAcquireRequest request;
        request.Entry.Id = "empty";
        request.Entry.Name = "Empty";
        request.Entry.Source.Type = ProjectSourceType::Local;
        request.Entry.Source.Path = "empty";
        request.CatalogRoot = root / "templates";
        request.Destination = root / "projects" / "Acquired";
        request.DisplayName = "Acquired";
        ASSERT_TRUE(acquisition.Start(request));
        status = WaitForAcquisition(acquisition);
        release.set_value();
        held.Wait();
    }
    EXPECT_EQ(status.State, ProjectAcquireState::Succeeded)
        << "the acquisition waited for the held compute worker (" << status.Error << ")";
    EXPECT_TRUE(fs::exists(root / "projects" / "Acquired" / "Assets" / "readme.txt"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Only the manifest's folder is extracted, with its prefix stripped; an unsafe entry is skipped.
TEST(ProjectAcquisition, AZipSourceExtractsItsInnerFolder)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"repo-main/", ""},
                                       {"repo-main/project/Assets/readme.txt", "project"},
                                       {"repo-main/project/../../escape.txt", "escaped"},
                                       {"repo-main/README.md", "repository readme"}}));

    const ProjectAcquireStatus status = AcquireLocalZip(root, zipFile, "repo-main/project");
    EXPECT_EQ(status.State, ProjectAcquireState::Succeeded) << status.Error;
    EXPECT_TRUE(fs::exists(root / "projects" / "Acquired" / "Assets" / "readme.txt"));
    EXPECT_FALSE(fs::exists(root / "projects" / "Acquired" / "README.md"));
    EXPECT_FALSE(fs::exists(root / "projects" / "escape.txt"));
    EXPECT_FALSE(fs::exists(root / "escape.txt"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(ProjectAcquisition, AZipSourceWithoutItsInnerFolderFails)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"repo-main/README.md", "repository readme"}}));

    const ProjectAcquireStatus status = AcquireLocalZip(root, zipFile, "repo-main/project");
    EXPECT_EQ(status.State, ProjectAcquireState::Failed);
    EXPECT_NE(status.Error.find("repo-main/project"), std::string::npos) << status.Error;

    std::error_code ec;
    fs::remove_all(root, ec);
}

// The system does not find projects/gone/../Acquired while "gone" is missing. The creation of the folders makes "gone"
// and then finds the user's folder, which stays. Windows takes the ".." out of a path first and finds the folder at once.
TEST(ProjectAcquisition, AFailedAcquisitionKeepsAFolderThatOnlyTheCreationFinds)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"readme.txt", "readme"}}));
    const fs::path file = root / "projects" / "Acquired" / "mine.txt";
    fs::create_directories(file.parent_path());
    std::ofstream(file) << "mine";

    const ProjectAcquireStatus status =
        AcquireLocalZipAs(root / "projects" / "gone" / ".." / "Acquired", zipFile, "no-such-folder");
    EXPECT_EQ(status.State, ProjectAcquireState::Failed);
    EXPECT_EQ(status.Error, kFolderIsNotEmpty);
    EXPECT_TRUE(fs::exists(file)) << "the failed acquisition deleted a file of the user";

    std::error_code ec;
    fs::remove_all(root, ec);
}

// An empty folder of the user takes a project, and it stays when the acquisition fails. A folder that the acquisition
// made goes.
TEST(ProjectAcquisition, AFailedAcquisitionRemovesOnlyTheFolderThatItMade)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"readme.txt", "readme"}}));
    const fs::path mine = root / "projects" / "Mine";
    const fs::path made = root / "projects" / "Made";
    fs::create_directories(mine);

    EXPECT_EQ(AcquireLocalZipAs(mine, zipFile, "no-such-folder").State, ProjectAcquireState::Failed);
    EXPECT_TRUE(fs::is_directory(mine));
    EXPECT_EQ(AcquireLocalZipAs(made, zipFile, "no-such-folder").State, ProjectAcquireState::Failed);
    EXPECT_FALSE(fs::exists(made));
    EXPECT_EQ(AcquireLocalZipAs(mine, zipFile, "").State, ProjectAcquireState::Succeeded);
    EXPECT_TRUE(fs::exists(mine / "readme.txt"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A person can put a file into the new folder while a download runs. The file stays, also when the download fails, and
// the project is not written beside it.
TEST(ProjectAcquisition, AFileThatComesIntoTheFolderDuringADownloadStays)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"readme.txt", "readme"}}));
    std::string archive;
    {
        std::ifstream in(zipFile, std::ios::binary);
        archive.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    for (const bool arrives : {false, true})
    {
        SCOPED_TRACE(arrives ? "the archive arrives" : "the download fails");
        const fs::path destination = root / "projects" / (arrives ? "Arrives" : "Fails");
        const fs::path file = destination / "mine.txt";
        const std::string reply = (arrives ? "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(archive.size())
                                           : std::string("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0")) +
                                  "\r\nConnection: close\r\n\r\n" + (arrives ? archive : std::string());
        const GameEngine::LoopbackServer server([&](GameEngine::LoopbackServer&, GameEngine::SocketHandle client) {
            std::ofstream(file) << "mine";
            GameEngine::LoopbackServer::Send(client, reply);
        });
        ProjectCatalogSource source;
        source.Type = ProjectSourceType::Zip;
        source.Url = server.Url("/project.zip");

        const ProjectAcquireStatus status = AcquireAs(destination, source);
        EXPECT_GT(server.RequestCount(), 0);
        EXPECT_EQ(status.State, ProjectAcquireState::Failed);
        if (arrives)
            EXPECT_EQ(status.Error, kFolderIsNotEmpty);
        EXPECT_TRUE(fs::exists(file)) << "the acquisition deleted a file of the user (" << status.Error << ")";
        EXPECT_FALSE(fs::exists(destination / "readme.txt"));
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A clone goes into the user's empty folder and does not take its place: here the folder is a link to another one.
TEST(ProjectAcquisition, ACloneGoesIntoTheFolderThatWasThere)
{
    if (!GameEngine::TestUtils::GitFolder::IsGitInstalled() || !ProjectAcquisition::IsGitAvailable())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path repository = root / "repository";
    const fs::path elsewhere = root / "elsewhere";
    const fs::path destination = root / "projects" / "Acquired";
    fs::create_directories(repository / "Assets");
    fs::create_directories(elsewhere);
    fs::create_directories(destination.parent_path());
    ASSERT_TRUE(GameEngine::TestUtils::MakeFolderLink(destination, elsewhere));
    {
        const GameEngine::TestUtils::GitFolder git(repository);
        git.Init();
        std::ofstream(repository / "readme.txt") << "readme";
        std::ofstream(repository / "Assets" / "note.txt") << "note";
        git.CommitAll("first");

        ProjectCatalogSource source;
        source.Type = ProjectSourceType::Git;
        source.Url = GameEngine::PathToUtf8(repository);
        const ProjectAcquireStatus status = AcquireAs(destination, source);
        EXPECT_EQ(status.State, ProjectAcquireState::Succeeded) << status.Error;
    }
    EXPECT_TRUE(fs::exists(elsewhere / "readme.txt")) << "the project is not in the folder that was there";
    EXPECT_TRUE(fs::exists(elsewhere / "Assets" / "note.txt"));
    EXPECT_FALSE(fs::exists(elsewhere / ".git"));
    EXPECT_FALSE(GameEngine::TestUtils::LinkTargetOf(destination).empty()) << "the link is gone";

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A folder that the user may not list is refused, and the notice does not say that files are in it.
TEST(ProjectAcquisition, AFolderThatCannotBeListedIsRefusedWithTheReason)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"readme.txt", "readme"}}));
    const fs::path file = root / "projects" / "Acquired" / "mine.txt";
    fs::create_directories(file.parent_path());
    std::ofstream(file) << "mine";

    ProjectAcquireStatus status;
    bool isUnreadable = false;
    {
        const GameEngine::TestUtils::UnreadableFolder folder(file.parent_path());
        isUnreadable = folder.IsUnreadable();
        if (isUnreadable)
            status = AcquireLocalZip(root, zipFile, "");
    }
    if (isUnreadable)
    {
        EXPECT_EQ(status.State, ProjectAcquireState::Failed);
        EXPECT_TRUE(status.Error.starts_with("The system does not tell if the destination folder is empty: "))
            << status.Error;
        EXPECT_TRUE(fs::exists(file));
        EXPECT_FALSE(fs::exists(file.parent_path() / "readme.txt"));
    }

    std::error_code ec;
    fs::remove_all(root, ec);
    if (!isUnreadable)
        GTEST_SKIP() << "This user can list each folder";
}

// Entry names are UTF-8; the extracted files have the same names on every platform.
TEST(ProjectAcquisition, AZipSourceKeepsNonAsciiNames)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"readme.txt", "readme"}, {"Assets/Gr\xC3\xB6\xC3\x9F" "e/caf\xC3\xA9.txt", "cafe"}}));

    const ProjectAcquireStatus status = AcquireLocalZip(root, zipFile, "");
    EXPECT_EQ(status.State, ProjectAcquireState::Succeeded) << status.Error;
    const fs::path assets = root / "projects" / "Acquired" / "Assets";
    EXPECT_TRUE(fs::exists(assets / fs::path(u8"Gr\u00F6\u00DFe") / fs::path(u8"caf\u00E9.txt")));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// A project archive whose files are larger than the import limit writes nothing, and the
// notice says what to do instead.
TEST(ProjectAcquisition, AZipSourcePastTheImportLimitWritesNothingAndSaysWhatToDo)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"a.bin", "a"}, {"b.bin", "b"}, {"c.bin", "c"}}));
    std::string bytes;
    {
        std::ifstream in(zipFile, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    // Three entries of almost 4 GiB each declare more than the 8 GiB limit together.
    SetDeclaredSizes(bytes, 0xFFFF0000u);
    std::ofstream(zipFile, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));

    const ProjectAcquireStatus status = AcquireLocalZip(root, zipFile, "");
    EXPECT_EQ(status.State, ProjectAcquireState::Failed);
    EXPECT_EQ(status.Error, "The project is larger than 8 GiB, the most an archive import writes. Extract the "
                            "archive yourself, then import the folder from the Folder tab.");
    EXPECT_FALSE(fs::exists(root / "projects" / "Acquired" / "a.bin"));

    std::error_code ec;
    fs::remove_all(root, ec);
}

// An older zip tool writes a name in a code page such as 437 ("caf\x82.txt" for café.txt). The
// import leaves that file out and extracts the rest.
TEST(ProjectAcquisition, AZipSourceLeavesOutANameThatIsNotUtf8)
{
    const fs::path root = MakeScratchRoot();
    const ScopedEditorUserDataRoot userDataRoot(root / "user");
    const fs::path zipFile = root / "project.zip";
    ASSERT_TRUE(WriteTestZip(zipFile, {{"readme.txt", "readme"}, {"Assets/caf_.txt", "cafe"}}));
    std::string bytes;
    {
        std::ifstream in(zipFile, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    bytes = GameEngine::ReplaceAll(std::move(bytes), "caf_.txt", "caf\x82.txt");
    std::ofstream(zipFile, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));

    const ProjectAcquireStatus status = AcquireLocalZip(root, zipFile, "");
    EXPECT_EQ(status.State, ProjectAcquireState::Succeeded) << status.Error;
    const fs::path project = root / "projects" / "Acquired";
    EXPECT_TRUE(fs::exists(project / "readme.txt"));
    std::error_code ec;
    EXPECT_TRUE(fs::is_empty(project / "Assets", ec));

    fs::remove_all(root, ec);
}

// An exception inside the acquisition ends it as failed, with the exception's message, and
// removes the folder it made. The template copy throws when path::string() cannot spell a name.
TEST(ProjectAcquisition, AnExceptionEndsTheAcquisitionWithItsMessage)
{
    const fs::path emojiFile(u8"\U0001F600.txt");
    if (!PathStringThrows(emojiFile))
        GTEST_SKIP() << "path::string() spells an emoji name here (not Windows, or a UTF-8 code page), so nothing throws";
    const fs::path root = MakeScratchRoot();
    fs::create_directories(root / "templates" / "emoji");
    std::ofstream(root / "templates" / "emoji" / emojiFile) << "template";
    const ScopedEditorUserDataRoot userDataRoot(root / "user");

    JobSystem::WorkStealingThreadPool pool(1);
    ProjectAcquisition acquisition(pool);
    ProjectAcquireRequest request;
    request.Entry.Id = "emoji";
    request.Entry.Name = "Emoji";
    request.Entry.Source.Type = ProjectSourceType::Local;
    request.Entry.Source.Path = "emoji";
    request.CatalogRoot = root / "templates";
    request.Destination = root / "projects" / "Acquired";
    request.DisplayName = "Acquired";
    ASSERT_TRUE(acquisition.Start(request));
    const ProjectAcquireStatus status = WaitForAcquisition(acquisition);
    ASSERT_EQ(status.State, ProjectAcquireState::Failed) << status.Error;
    EXPECT_TRUE(status.Error.starts_with("The project could not be created: ")) << status.Error;
    EXPECT_FALSE(fs::exists(root / "projects" / "Acquired"));

    std::error_code ec;
    fs::remove_all(root, ec);
}
