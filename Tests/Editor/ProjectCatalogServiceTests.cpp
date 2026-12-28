// The community catalog fetch is a job of the service's "Project catalog" channel:
// it holds no compute worker, and the service's destructor waits for a fetch in
// flight, because the fetch writes its snapshot into the service.

#include <gtest/gtest.h>

#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Projects/ProjectCatalogService.h"
#include "ScopedEditorUserDataRoot.h"
#include "Types/PathUtils.h"
#include "../TestTempDir.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using GameEngine::Editor::CommunityCatalogSnapshot;
using GameEngine::Editor::CommunityCatalogState;
using GameEngine::Editor::ProjectCatalogService;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;

namespace
{

constexpr const char* kManifest =
    R"({"schemaVersion": 1, "name": "Test", "projects": [{"id": "test-project", "name": "Test Project"}]})";

// A user data root of its own (GE_EDITOR_USER_DATA_ROOT) whose preferences point the
// community catalog at `source`. The destructor puts back the variable, then removes the folder.
class ScopedUserDataRoot
{
  public:
    explicit ScopedUserDataRoot(const fs::path& source)
        : m_Folder(MakeUniqueTempDirectory("ge_catalog"))
        , m_Variable(m_Folder.Path() / "user")
    {
        fs::create_directories(m_Folder.Path() / "user");
        std::ofstream prefs(m_Folder.Path() / "user" / "Preferences.json");
        prefs << R"({"communityManifestSource": ")" << source.generic_string() << R"("})";
    }
    const fs::path& Root() const { return m_Folder.Path(); }

  private:
    ScopedTempDir m_Folder;
    ScopedEditorUserDataRoot m_Variable;
};

// Releases the held job only after the pool's shutdown gate is set. The blocking thread
// then takes no other job, and the shutdown cancels the queued fetch, so the fetch never
// writes into a service that is already freed.
void ReleaseAfterTheShutdownGate(JobSystem::WorkStealingThreadPool& pool, std::promise<void>& release)
{
    std::future<void> shutDown = std::async(std::launch::async, [&pool]() { pool.Shutdown(); });
    while (!pool.IsShuttingDown())
        std::this_thread::yield();
    release.set_value();
    shutDown.wait();
}

} // namespace

// With the pool's only compute worker held, a fetch from a local manifest still
// completes: it runs on a blocking thread of the catalog's channel.
TEST(ProjectCatalogService, AFetchHoldsNoComputeWorker)
{
    const ScopedTempDir sourceFolder(MakeUniqueTempDirectory("ge_catalog_source"));
    const fs::path manifest = sourceFolder.Path() / "manifest.json";
    {
        std::ofstream out(manifest);
        out << kManifest;
    }
    ScopedUserDataRoot userData(manifest);

    // Declared before the pool: the job can still be inside set_value() after the wait returns.
    std::promise<void> workerHeld;
    JobSystem::WorkStealingThreadPool pool(1);
    std::promise<void> release;
    JobSystem::TaskHandle held = pool.Submit([&workerHeld, released = release.get_future().share()]() {
        workerHeld.set_value();
        released.wait();
    });
    workerHeld.get_future().wait();

    bool readyWhileHeld = false;
    {
        ProjectCatalogService service(pool);
        service.RequestCommunityFetch();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        CommunityCatalogSnapshot snapshot;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (service.PollCommunity(snapshot) && snapshot.State == CommunityCatalogState::Ready)
            {
                readyWhileHeld = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        release.set_value();
        held.Wait();
        EXPECT_TRUE(readyWhileHeld) << "the fetch waited for the held compute worker";
        if (readyWhileHeld)
        {
            ASSERT_EQ(snapshot.Catalog.Entries.size(), 1u);
            EXPECT_EQ(snapshot.Catalog.Entries[0].Id, "test-project");
        }
    }
}

// A remote thumbnail is cached under "<id>-<hex><ext>", where hex is the 64-bit FNV-1a
// of the URL's bytes (a reference value computed apart from the engine). The manifest
// source is missing, so the fetch uses the last-good cached manifest with downloads off:
// the name either finds the cached file or the reference is cleared, with no network call.
TEST(ProjectCatalogService, ACachedThumbnailIsNamedByTheFnv1a64OfItsUrl)
{
    const ScopedTempDir sourceFolder(MakeUniqueTempDirectory("ge_catalog_source"));
    ScopedUserDataRoot userData(sourceFolder.Path() / "missing.json");
    const fs::path cacheRoot = userData.Root() / "user" / "CommunityCache";
    fs::create_directories(cacheRoot / "thumbnails");
    {
        std::ofstream out(cacheRoot / "manifest.json", std::ios::binary);
        out << "{\"schemaVersion\": 1, \"name\": \"Test\", \"projects\": [{\"id\": \"cached-project\", "
               "\"name\": \"Cached Project\", \"thumbnail\": \"https://example.invalid/art/caf\xC3\xA9.png\"}]}";
    }
    {
        std::ofstream out(cacheRoot / "thumbnails" / "cached-project-c0f02665da59a8e7.png", std::ios::binary);
        out << "png";
    }

    JobSystem::WorkStealingThreadPool pool(1);
    ProjectCatalogService service(pool);
    service.RequestCommunityFetch();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    CommunityCatalogSnapshot snapshot;
    bool ready = false;
    while (!ready && std::chrono::steady_clock::now() < deadline)
    {
        ready = service.PollCommunity(snapshot) && snapshot.State == CommunityCatalogState::Ready;
        if (!ready)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(ready) << "the fetch did not fall back to the cached manifest";
    EXPECT_TRUE(snapshot.FromCache);
    ASSERT_EQ(snapshot.Catalog.Entries.size(), 1u);
    EXPECT_TRUE(snapshot.Catalog.Entries[0].ThumbnailRef.ends_with("/thumbnails/cached-project-c0f02665da59a8e7.png"))
        << "thumbnail reference: '" << snapshot.Catalog.Entries[0].ThumbnailRef << "'";
}

// A local thumbnail reference is UTF-8 text from the manifest: one in a folder whose name holds a Greek and a Hebrew
// letter, which no single-byte code page holds together, is found and kept. The source is missing, so the fetch
// reads the cached manifest and resolves the reference against the source's folder.
TEST(ProjectCatalogService, ALocalThumbnailInAFolderWithLettersOfTwoScriptsIsKept)
{
    constexpr const char* kThumbnail = "\xCE\xA9\xD7\x90/art.png";
    const ScopedTempDir sourceFolder(MakeUniqueTempDirectory("ge_catalog_source"));
    {
        const fs::path image = sourceFolder.Path() / GameEngine::PathFromUtf8(kThumbnail);
        fs::create_directories(image.parent_path());
        std::ofstream out(image, std::ios::binary);
        out << "png";
    }
    ScopedUserDataRoot userData(sourceFolder.Path() / "missing.json");
    const fs::path cacheRoot = userData.Root() / "user" / "CommunityCache";
    fs::create_directories(cacheRoot);
    {
        std::ofstream out(cacheRoot / "manifest.json", std::ios::binary);
        out << "{\"schemaVersion\": 1, \"name\": \"Test\", \"projects\": [{\"id\": \"local-art\", "
               "\"name\": \"Local Art\", \"thumbnail\": \""
            << kThumbnail << "\"}]}";
    }

    JobSystem::WorkStealingThreadPool pool(1);
    ProjectCatalogService service(pool);
    service.RequestCommunityFetch();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    CommunityCatalogSnapshot snapshot;
    bool ready = false;
    while (!ready && std::chrono::steady_clock::now() < deadline)
    {
        ready = service.PollCommunity(snapshot) && snapshot.State == CommunityCatalogState::Ready;
        if (!ready)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(ready) << "the fetch did not fall back to the cached manifest";
    ASSERT_EQ(snapshot.Catalog.Entries.size(), 1u);
    EXPECT_EQ(snapshot.Catalog.Entries[0].ThumbnailRef,
              GameEngine::PathToUtf8(sourceFolder.Path()) + "/" + kThumbnail);
}

// The fetch is requested and queued behind the pool's only blocking thread, which a job of
// the test's own channel holds: the fetch is not inside its body. Destroying the service then
// waits for that fetch, which writes into the service when it runs, and does not free it first.
TEST(ProjectCatalogService, DestroyingTheServiceWaitsForTheFetchItRequested)
{
    // The source is missing: the fetch fails when it runs, and still writes its snapshot into the service.
    const ScopedTempDir sourceFolder(MakeUniqueTempDirectory("ge_catalog_source"));
    ScopedUserDataRoot userData(sourceFolder.Path() / "missing.json");

    // Declared before the pool: the job can still be inside set_value() after the wait returns.
    std::promise<void> threadHeld;
    std::promise<void> release;
    JobSystem::WorkStealingThreadPool pool(1, 1);
    JobSystem::JobChannel holdChannel(pool, {.Name = "Project catalog test", .MaxRunning = 1});
    holdChannel.Enqueue([&threadHeld, released = release.get_future().share()]() {
        threadHeld.set_value();
        released.wait();
    });
    threadHeld.get_future().wait();

    auto service = std::make_unique<ProjectCatalogService>(pool);
    service->RequestCommunityFetch();

    // A destroy that waits cannot return while the job is held, so load never fails a correct
    // service. A destroy that does not wait passes only when load stalls it past this bound.
    constexpr auto kReturnBound = std::chrono::milliseconds(300);
    std::future<void> destroyed = std::async(std::launch::async, [&service]() { service.reset(); });
    const bool returnedWhileHeld = destroyed.wait_for(kReturnBound) == std::future_status::ready;
    if (returnedWhileHeld)
        ReleaseAfterTheShutdownGate(pool, release);
    else
        release.set_value();
    destroyed.wait();
    EXPECT_FALSE(returnedWhileHeld)
        << "the service was freed while the fetch that it requested, which writes into it, was still queued";
}
