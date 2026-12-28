// Persistence gate for the browser build's project storage (web platform plan,
// Phase 7): does a write to the OPFS mount survive the page?
//
// The claim being tested is not "the write returned success" — a MEMFS write
// does that too and is gone on reload. So this smoke keeps a counter file on
// the mount and reports the value it found there. A reload re-instantiates the
// module with fresh linear memory, so run=2 on the second load can only have
// come off the browser's storage.
//
// The same holds for a file that is published over an older one, as each save of a project does: the page before put
// its text in place with a rename, which only the browser's own storage can show.
//
// Serve build/<preset>/bin and load WebStorageBrowserSmoke.html, or drive it
// with Tools/Web/browser_gate.py --page WebStorageBrowserSmoke.html --reloads 2.
// The third page is the first one that reads a file which was published over an older one.

#include "FileSystem/FileSystem.h"
#include "FileSystem/MarkedCopy.h"
#include "FileSystem/SharedFileRead.h"
#include "Platform/UnfinishedCopyMarker.h"
#include "Platform/WebPersistentStorage.h"

#include <emscripten/emscripten.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace
{

using GameEngine::FileSystem::ReplaceFileContents;

// The mount the editor uses for project content, so this gate exercises the
// same path and not a private one.
constexpr const char kMountPoint[] = "/project";
constexpr const char kCounterFile[] = "/project/persistence-probe.txt";

// A directory under the mount: the counter alone would pass even if only the
// mount root were writable, and a project is a tree.
constexpr const char kNestedDir[] = "/project/Assets/Scenes";
constexpr const char kNestedFile[] = "/project/Assets/Scenes/probe.scene";
constexpr const char kPublishedFile[] = "/project/Assets/Scenes/published.scene";
constexpr const char kReadFile[] = "/project/Assets/Scenes/read.scene";

// A copy of a project that a closed page stopped, with a file that the new copy does not have.
constexpr const char kUnfinishedCopy[] = "/project/UnfinishedCopy";

// The start of the web editor deletes such a copy and makes it again, from the main thread and before the first frame.
// A hang here is a failure too: the editor would hang at each start.
bool RepairsAnUnfinishedCopy()
{
    using GameEngine::FileSystem::CopyMarker;
    using GameEngine::FileSystem::ReadCopyMarker;
    const std::filesystem::path copy = kUnfinishedCopy;
    const std::filesystem::path left = copy / "Assets" / "Folder" / "left.over";
    std::error_code ec;
    std::filesystem::create_directories(left.parent_path(), ec);
    std::ofstream(copy / GameEngine::Platform::kUnfinishedCopyMarker, std::ios::binary)
        << GameEngine::Platform::kUnfinishedCopyText;
    std::ofstream(left) << "part";
    if (!std::filesystem::exists(left, ec) || ReadCopyMarker(copy) != CopyMarker::Whole)
        return false;
    std::printf("OPFSSMOKE: repairing an unfinished copy\n");
    return GameEngine::FileSystem::CopyTreeMarked(kNestedDir, copy) &&
           ReadCopyMarker(copy) == CopyMarker::None && !std::filesystem::exists(copy / "Assets", ec) &&
           std::filesystem::exists(copy / "probe.scene", ec);
}

int ReadCounter()
{
    std::ifstream in(kCounterFile);
    if (!in)
    {
        return 0;
    }
    int value = 0;
    in >> value;
    return in.fail() ? -1 : value;
}

bool WriteCounter(int value)
{
    std::ofstream out(kCounterFile, std::ios::trunc);
    if (!out)
    {
        return false;
    }
    out << value << "\n";
    out.close();
    return !out.fail();
}

std::string ReadText(const char* path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string PublishedText(int run)
{
    return "published by run " + std::to_string(run) + "\n";
}

// Checks what the run before published, then publishes this run's text over it. A folder refuses a file, and stays.
bool CheckPublication(int run)
{
    if (run > 1 && ReadText(kPublishedFile) != PublishedText(run - 1))
    {
        std::printf("OPFSSMOKE: FAIL the file of the run before holds '%s'\n", ReadText(kPublishedFile).c_str());
        return false;
    }
    std::string reason;
    if (!ReplaceFileContents(kPublishedFile, PublishedText(run), &reason) ||
        ReadText(kPublishedFile) != PublishedText(run))
    {
        std::printf("OPFSSMOKE: FAIL publish over an existing file (%s)\n", reason.c_str());
        return false;
    }
    if (ReplaceFileContents(kNestedDir, "text", &reason) ||
        ReadText(kPublishedFile) != PublishedText(run))
    {
        std::printf("OPFSSMOKE: FAIL a file took the place of a folder\n");
        return false;
    }
    std::printf("OPFSSMOKE: published over run %d, a folder refused a file (%s)\n", run - 1, reason.c_str());
    return true;
}

// After a refused save of kPublishedFile: the file is as `run` published it, the temporary one is gone, and `reason` has
// the cause.
bool IsKept(int run, const std::string& reason, const char* cause)
{
    bool isTemporaryLeft = false;
    for (const auto& entry : std::filesystem::directory_iterator(kNestedDir))
        isTemporaryLeft = isTemporaryLeft || entry.path().extension() == ".tmp";
    const std::string kept = ReadText(kPublishedFile);
    const bool isRight = !isTemporaryLeft && kept == PublishedText(run) && reason.find(cause) != std::string::npos;
    std::printf("OPFSSMOKE: %srefused save: reason '%s', temporary file left %d, kept '%s'\n", isRight ? "" : "FAIL ",
                reason.c_str(), isTemporaryLeft, kept.c_str());
    return isRight;
}

// The browser itself refuses a move over a file that is open for writing, and a write that its storage has no room for.
// The next publication works.
bool CheckThatTheBrowserRefuses(int run)
{
    std::string reason;
    {
        const std::ofstream writer(kPublishedFile, std::ios::binary | std::ios::app);
        if (ReplaceFileContents(kPublishedFile, "refused\n", &reason))
        {
            std::printf("OPFSSMOKE: FAIL a file took the place of one that is open for writing\n");
            return false;
        }
    }
    if (!IsKept(run, reason, "another tab"))
        return false;

    // 32 TB: more than a browser gives to a site on any disk. The byte is refused, so nothing of it is stored.
    constexpr std::streamoff kPastEachQuota = std::streamoff{1} << 45;
    const auto writeFarAway = [](std::ostream& out) { out.seekp(kPastEachQuota).put('x'); };
    if (ReplaceFileContents(kPublishedFile, writeFarAway, &reason))
    {
        std::printf("OPFSSMOKE: FAIL a save of 32 TB worked\n");
        return false;
    }
    if (!IsKept(run, reason, "storage for this site is full"))
        return false;

    const bool isNextPublished = ReplaceFileContents(kPublishedFile, PublishedText(run), &reason);
    std::printf("OPFSSMOKE: %snext publication %d\n", isNextPublished ? "" : "FAIL ", isNextPublished);
    return isNextPublished;
}

// A text of one letter. Each letter has its own size, so a text that a read cut at the size of another one shows.
std::string LettersOf(char letter)
{
    constexpr std::size_t kLeastBytes = std::size_t{256} * 1024;
    constexpr std::size_t kMoreBytesOfTheNextLetter = 4096;
    return std::string(kLeastBytes + kMoreBytesOfTheNextLetter * static_cast<std::size_t>(letter - 'a'), letter);
}

// Reads a file while another thread publishes over it. Each read gives one whole publication, and no reader stops a
// publication.
bool CheckReadsDuringPublications()
{
    constexpr int kPublications = 50;
    constexpr std::chrono::milliseconds kBetweenPublications{10};
    const auto publish = [](int i) {
        return ReplaceFileContents(kReadFile, LettersOf(static_cast<char>('a' + i % 26)));
    };
    std::atomic<int> refused = publish(0) ? 0 : 1;
    std::atomic<bool> isDone = false;
    std::thread publisher([&] {
        for (int i = 1; i < kPublications; ++i)
        {
            refused += publish(i) ? 0 : 1;
            std::this_thread::sleep_for(kBetweenPublications);
        }
        isDone = true;
    });
    int reads = 0;
    int wrong = 0;
    for (; !isDone; ++reads)
    {
        GameEngine::String text;
        if (!GameEngine::ReadFileTextShared(kReadFile, text) || text != LettersOf(text[0]))
            ++wrong;
    }
    publisher.join();
    const bool isRight = wrong == 0 && refused == 0;
    std::printf("OPFSSMOKE: %s%d reads during %d publications: %d wrong, %d publications refused\n",
                isRight ? "" : "FAIL ", reads, kPublications, wrong, refused.load());
    return isRight;
}

// Enumeration probes. std::filesystem::directory_iterator and raw opendir take
// different syscall paths, so a failure in one and not the other names the
// layer at fault instead of just "listing does not work".
void Probe(const char* label, const char* path)
{
    DIR* dir = opendir(path);
    if (dir == nullptr)
    {
        std::printf("OPFSSMOKE: %s opendir failed (%s)\n", label, std::strerror(errno));
        return;
    }
    int count = 0;
    std::string names;
    errno = 0;
    while (const dirent* entry = readdir(dir))
    {
        ++count;
        names += " ";
        names += entry->d_name;
    }
    const int readdirErrno = errno;
    closedir(dir);
    std::printf("OPFSSMOKE: %s opendir ok count=%d errno=%s names=%s\n", label, count,
                readdirErrno == 0 ? "0" : std::strerror(readdirErrno), names.c_str());
}

void Iterate(const char* label, const char* path)
{
    std::error_code ec;
    int count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(path, ec))
    {
        (void)entry;
        ++count;
    }
    std::printf("OPFSSMOKE: %s directory_iterator count=%d ec=%s\n", label, count,
                ec ? ec.message().c_str() : "0");
}

} // namespace

int main()
{
    std::printf("OPFSSMOKE: start\n");

    if (!GameEngine::Platform::Web::MountPersistentStorage(kMountPoint))
    {
        std::printf("OPFSSMOKE: FAIL mount\n");
        return 1;
    }
    std::printf("OPFSSMOKE: mounted %s\n", kMountPoint);

    const int previous = ReadCounter();
    if (previous < 0)
    {
        std::printf("OPFSSMOKE: FAIL counter file is unreadable\n");
        return 1;
    }
    const int run = previous + 1;
    if (!WriteCounter(run))
    {
        std::printf("OPFSSMOKE: FAIL write counter\n");
        return 1;
    }

    // std::filesystem against the mount, not just fopen: the editor resolves
    // project paths through it.
    std::error_code ec;
    std::filesystem::create_directories(kNestedDir, ec);
    if (ec)
    {
        std::printf("OPFSSMOKE: FAIL create_directories %s (%s)\n", kNestedDir,
                    ec.message().c_str());
        return 1;
    }
    {
        std::ofstream out(kNestedFile, std::ios::trunc);
        out << "run " << run << "\n";
    }
    const bool nestedExists = std::filesystem::exists(kNestedFile, ec) && !ec;
    const auto nestedSize = nestedExists ? std::filesystem::file_size(kNestedFile, ec) : 0;

    std::printf("OPFSSMOKE: run=%d nested=%d nestedBytes=%llu\n", run,
                nestedExists ? 1 : 0, static_cast<unsigned long long>(nestedSize));

    if (!CheckPublication(run) || !CheckThatTheBrowserRefuses(run) || !CheckReadsDuringPublications())
    {
        return 1;
    }

    // Directory enumeration is how the picker will find projects on the mount,
    // and how the asset registry scans it. Probed from both threads on purpose:
    // the OPFS backend proxies its work to a dedicated worker, and the browser's
    // main thread reaches that worker by a different route (ASYNCIFY unwinding)
    // than a pthread does (a blocking proxy call). A failure on one and not the
    // other names the route, not the filesystem.
    Probe("main-opendir-root", kMountPoint);
    Probe("main-opendir-nested", kNestedDir);
    Iterate("main-iterator-root", kMountPoint);
    Iterate("main-iterator-nested", kNestedDir);

    std::thread worker([] {
        Probe("thread-opendir-root", kMountPoint);
        Probe("thread-opendir-nested", kNestedDir);
        Iterate("thread-iterator-root", kMountPoint);
        Iterate("thread-iterator-nested", kNestedDir);
    });
    worker.join();

    if (!RepairsAnUnfinishedCopy())
    {
        std::printf("OPFSSMOKE: FAIL an unfinished copy was not made again\n");
        return 1;
    }
    std::printf("OPFSSMOKE: PASS run=%d\n", run);
    return 0;
}
